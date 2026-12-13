// minihost_chain.cpp
// Plugin chaining implementation

#include "minihost_chain.h"
#include "minihost.h"

#include <vector>
#include <memory>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cmath>
#include <algorithm>

// Ceiling on the MIDI events one plugin can hand the next within a
// single block. A producing plugin that exceeds it has its excess
// dropped, and counted, rather than allocating on the audio thread.
// It was 256, and the drop went unreported.
static constexpr int kChainMidiStageCapacity = 4096;

// Dry-path delay line for one plugin, so a dry/wet blend lines up with the
// wet signal's latency. Allocated by the first mh_chain_set_mix below 1.0
// and never replaced, so the audio thread can hold its pointer without a
// lock. Planar ring of `size` frames per channel.
struct DryDelay
{
    int size;
    int write = 0;  // audio thread only
    std::vector<float> data;
    DryDelay(int channels, int frames)
        : size(frames), data(static_cast<size_t>(channels) * frames, 0.0f) {}
};

// Longest plugin latency the dry path can match, in seconds.
static constexpr double kMaxDryDelaySeconds = 1.0;

struct MH_PluginChain
{
    ~MH_PluginChain()
    {
        if (dry_delay)
            for (size_t i = 0; i < plugins.size(); ++i)
                delete dry_delay[i].load();
    }

    std::vector<MH_Plugin*> plugins;

    // Pre-allocated intermediate buffers (n-1 for n plugins)
    // Each intermediate buffer has storage for all channels
    std::vector<std::vector<float>> intermediate_storage;
    std::vector<std::vector<float*>> intermediate_ptrs;

    // Channel counts at each stage
    std::vector<int> stage_channels;

    int max_block_size;
    double sample_rate;
    int num_input_channels;   // First plugin's input channels
    int num_output_channels;  // Last plugin's output channels

    // Persistent scratch buffers for mh_chain_process_auto chunk splitting.
    // Sized once at chain construction; reused across calls so the audio
    // thread never has to allocate.
    std::vector<const float*> autoChunkIn;
    std::vector<float*> autoChunkOut;
    std::vector<MH_MidiEvent> autoChunkMidiIn;
    std::vector<MH_MidiEvent> autoChunkMidiOut;

    // MIDI routing state. accepts/produces are cached at construction
    // because mh_get_info takes the plugin's mutex and the process path
    // runs on the audio thread. midi_stage is a ping-pong pair carrying
    // the stream from one plugin to the next: a producing plugin writes
    // into the buffer the next stage will read.
    std::vector<int> plugin_accepts_midi;
    std::vector<int> plugin_produces_midi;
    std::vector<MH_MidiEvent> midi_stage[2];
    // Events the last process call dropped; see mh_chain_get_midi_dropped.
    int midiDropped = 0;

    // Per-plugin dry/wet mix. Defaults to 1.0 (full wet).
    // dry_storage[i] is non-empty only for plugins where in_ch == out_ch;
    // for others, set_mix is rejected and mixes[i] stays at 1.0.
    std::vector<float> mixes;
    std::vector<int> plugin_in_ch;
    std::vector<int> plugin_out_ch;
    std::vector<std::vector<float>> dry_storage;
    std::vector<std::vector<float*>> dry_ptrs;
    // Per plugin; null until set_mix first asks for a blend.
    std::unique_ptr<std::atomic<DryDelay*>[]> dry_delay;
    int max_dry_delay = 0;  // frames: kMaxDryDelaySeconds at sample_rate
};

// Snapshot the per-plugin input into dry_storage[i] so the post-process
// dry-mix blend has the original signal. No-op for plugins without
// allocated snapshot storage (in_ch != out_ch).
static void snapshotDry(MH_PluginChain* chain, int i,
                         const float* const* inputs, int nframes)
{
    if (chain->dry_storage[i].empty()) return;
    int ch = chain->plugin_in_ch[i];
    for (int c = 0; c < ch; ++c)
    {
        if (inputs && inputs[c])
            std::memcpy(chain->dry_ptrs[i][c], inputs[c], sizeof(float) * nframes);
        else
            std::memset(chain->dry_ptrs[i][c], 0, sizeof(float) * nframes);
    }
}

// Replace the dry snapshot with the input from `latency` frames ago, the
// plugin's current latency, so it lines up with the wet output. Runs every
// block once the line exists, so a later mix change starts from history.
static void delayDry(MH_PluginChain* chain, int i, DryDelay& d, int nframes)
{
    int latency = mh_get_latency_samples_rt(chain->plugins[i]);
    latency = std::max(0, std::min(latency, d.size - nframes));
    for (int c = 0; c < chain->plugin_in_ch[i]; ++c)
    {
        float* ring = d.data.data() + static_cast<size_t>(c) * d.size;
        float* dry = chain->dry_ptrs[i][c];
        for (int n = 0; n < nframes; ++n)
        {
            ring[(d.write + n) % d.size] = dry[n];
            dry[n] = ring[(d.write + n - latency + d.size) % d.size];
        }
    }
    d.write = (d.write + nframes) % d.size;
}

// Blend the plugin's wet output with its dry snapshot:
//   out[c][n] = mix * out[c][n] + (1 - mix) * dry[c][n]
// Skipped when mix is at its full-wet default or the plugin is
// ineligible (no snapshot storage).
static void applyMix(MH_PluginChain* chain, int i,
                      float* const* outputs, int nframes)
{
    if (chain->dry_storage[i].empty()) return;
    if (DryDelay* d = chain->dry_delay[i].load(std::memory_order_acquire))
        delayDry(chain, i, *d, nframes);
    float mix = chain->mixes[i];
    if (mix >= 1.0f) return;
    if (!outputs) return;  // a NULL table is allowed: output is discarded
    int ch = chain->plugin_out_ch[i];
    float dry_gain = 1.0f - mix;
    for (int c = 0; c < ch; ++c)
    {
        if (!outputs[c]) continue;
        const float* dry = chain->dry_ptrs[i][c];
        float* wet = outputs[c];
        for (int n = 0; n < nframes; ++n)
            wet[n] = mix * wet[n] + dry_gain * dry[n];
    }
}

static void setErr(char* buf, size_t n, const char* msg)
{
    if (buf == nullptr || n == 0) return;
    std::snprintf(buf, n, "%s", msg);
}

MH_PluginChain* mh_chain_create(MH_Plugin** plugins, int num_plugins,
                                 char* err_buf, size_t err_buf_size)
{
    if (plugins == nullptr || num_plugins <= 0)
    {
        setErr(err_buf, err_buf_size, "Plugin array is empty or null");
        return nullptr;
    }

    // Validate all plugins are non-null
    for (int i = 0; i < num_plugins; ++i)
    {
        if (plugins[i] == nullptr)
        {
            char msg[256];
            std::snprintf(msg, sizeof(msg), "Plugin at index %d is null", i);
            setErr(err_buf, err_buf_size, msg);
            return nullptr;
        }
        // One instance twice would advance its state twice per block.
        for (int j = 0; j < i; ++j)
        {
            if (plugins[j] == plugins[i])
            {
                char msg[256];
                std::snprintf(msg, sizeof(msg),
                              "Plugin at index %d is the same instance as index %d",
                              i, j);
                setErr(err_buf, err_buf_size, msg);
                return nullptr;
            }
        }
    }

    // Check all plugins have the same sample rate
    double sample_rate = mh_get_sample_rate(plugins[0]);
    for (int i = 1; i < num_plugins; ++i)
    {
        double rate = mh_get_sample_rate(plugins[i]);
        if (std::fabs(rate - sample_rate) > 0.1)  // Allow tiny floating point differences
        {
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                         "Sample rate mismatch: plugin 0 has %.0f Hz, plugin %d has %.0f Hz",
                         sample_rate, i, rate);
            setErr(err_buf, err_buf_size, msg);
            return nullptr;
        }
    }

    // Get info for each plugin to determine channel counts
    std::vector<MH_Info> infos(num_plugins);
    for (int i = 0; i < num_plugins; ++i)
    {
        if (!mh_get_info(plugins[i], &infos[i]))
        {
            char msg[256];
            std::snprintf(msg, sizeof(msg), "Failed to get info for plugin %d", i);
            setErr(err_buf, err_buf_size, msg);
            return nullptr;
        }
    }

    // Determine intermediate buffer sizes
    // Between plugin i and i+1, we need max(plugin[i].out_ch, plugin[i+1].in_ch)
    // to handle both cases where we need to truncate or zero-pad
    std::vector<int> inter_channels;
    for (int i = 0; i < num_plugins - 1; ++i)
    {
        int out_ch = infos[i].num_output_ch;
        int in_ch = infos[i + 1].num_input_ch;
        inter_channels.push_back(std::max(out_ch, in_ch));
    }

    // Create the chain
    auto* chain = new MH_PluginChain();
    chain->plugins.assign(plugins, plugins + num_plugins);
    chain->sample_rate = sample_rate;
    chain->num_input_channels = infos[0].num_input_ch;
    chain->num_output_channels = infos[num_plugins - 1].num_output_ch;

    // The chain can only accept blocks every member can process, so its limit
    // is the minimum across the plugins. Previously this was hard-coded to
    // 8192: mh_chain_get_max_block_size then advertised a ceiling no member
    // could honour, so a caller sizing blocks against it passed validation and
    // failed inside mh_process with an error naming neither the real limit nor
    // the plugin that imposed it. It also over-allocated every intermediate and
    // dry-mix buffer to 8192 frames regardless of need.
    chain->max_block_size = mh_get_max_block_size(plugins[0]);
    for (int i = 1; i < num_plugins; ++i)
    {
        const int mbs = mh_get_max_block_size(plugins[i]);
        if (mbs < chain->max_block_size)
            chain->max_block_size = mbs;
    }
    if (chain->max_block_size <= 0)
    {
        setErr(err_buf, err_buf_size,
               "Could not determine a usable max block size for the chain "
               "(a plugin reports <= 0)");
        delete chain;   // allocated above; every earlier bail-out precedes it
        return nullptr;
    }

    // Store stage channel counts (outputs of each plugin)
    for (int i = 0; i < num_plugins; ++i)
    {
        chain->stage_channels.push_back(infos[i].num_output_ch);
    }

    // Pre-size scratch vectors used by mh_chain_process_auto so the audio
    // thread never allocates. Capacity is the chain's I/O channel count and
    // a generous MIDI-event ceiling matching the C API's documented limit.
    chain->autoChunkIn.resize(chain->num_input_channels);
    chain->autoChunkOut.resize(chain->num_output_channels);
    chain->autoChunkMidiIn.reserve(kChainMidiStageCapacity);
    chain->autoChunkMidiOut.resize(kChainMidiStageCapacity);

    // Cached MIDI capabilities and the inter-stage MIDI buffers.
    chain->plugin_accepts_midi.resize(num_plugins);
    chain->plugin_produces_midi.resize(num_plugins);
    for (int i = 0; i < num_plugins; ++i)
    {
        chain->plugin_accepts_midi[i] = infos[i].accepts_midi;
        chain->plugin_produces_midi[i] = infos[i].produces_midi;
    }
    chain->midi_stage[0].resize(kChainMidiStageCapacity);
    chain->midi_stage[1].resize(kChainMidiStageCapacity);

    // Per-plugin dry/wet mix state. Snapshot storage is only allocated
    // for plugins where in_ch == out_ch (the eligibility rule for mix);
    // all others stay at full-wet mix=1.0 forever.
    chain->mixes.assign(num_plugins, 1.0f);
    chain->dry_delay.reset(new std::atomic<DryDelay*>[num_plugins]);
    for (int i = 0; i < num_plugins; ++i)
        chain->dry_delay[i].store(nullptr);
    chain->max_dry_delay =
        static_cast<int>(std::ceil(kMaxDryDelaySeconds * chain->sample_rate));
    chain->plugin_in_ch.resize(num_plugins);
    chain->plugin_out_ch.resize(num_plugins);
    chain->dry_storage.resize(num_plugins);
    chain->dry_ptrs.resize(num_plugins);
    for (int i = 0; i < num_plugins; ++i)
    {
        int in_c = infos[i].num_input_ch;
        int out_c = infos[i].num_output_ch;
        chain->plugin_in_ch[i] = in_c;
        chain->plugin_out_ch[i] = out_c;
        if (in_c == out_c && in_c > 0)
        {
            chain->dry_storage[i].assign(in_c * chain->max_block_size, 0.0f);
            chain->dry_ptrs[i].resize(in_c);
            for (int c = 0; c < in_c; ++c)
                chain->dry_ptrs[i][c] =
                    chain->dry_storage[i].data() + c * chain->max_block_size;
        }
    }

    // Allocate intermediate buffers (n-1 buffers for n plugins)
    chain->intermediate_storage.resize(num_plugins - 1);
    chain->intermediate_ptrs.resize(num_plugins - 1);

    for (int i = 0; i < num_plugins - 1; ++i)
    {
        int channels = inter_channels[i];
        int buffer_size = channels * chain->max_block_size;

        chain->intermediate_storage[i].resize(buffer_size, 0.0f);
        chain->intermediate_ptrs[i].resize(channels);

        // Set up channel pointers
        for (int ch = 0; ch < channels; ++ch)
        {
            chain->intermediate_ptrs[i][ch] =
                chain->intermediate_storage[i].data() + ch * chain->max_block_size;
        }
    }

    return chain;
}

void mh_chain_close(MH_PluginChain* chain)
{
    if (chain == nullptr) return;
    // Note: We do NOT close the individual plugins - caller owns them
    delete chain;
}

int mh_chain_process(MH_PluginChain* chain,
                     const float* const* inputs,
                     float* const* outputs,
                     int nframes)
{
    return mh_chain_process_midi_io(chain, inputs, outputs, nframes,
                                    nullptr, 0, nullptr, 0, nullptr);
}

int mh_chain_process_midi_io(MH_PluginChain* chain,
                             const float* const* inputs,
                             float* const* outputs,
                             int nframes,
                             const MH_MidiEvent* midi_in,
                             int num_midi_in,
                             MH_MidiEvent* midi_out,
                             int midi_out_capacity,
                             int* num_midi_out)
{
    return mh_chain_process_midi_io_pool(
        chain, inputs, outputs, nframes, midi_in, num_midi_in,
        midi_out, midi_out_capacity, num_midi_out,
        nullptr);
}


int mh_chain_process_midi_io_pool(MH_PluginChain* chain,
                                  const float* const* inputs,
                                  float* const* outputs,
                                  int nframes,
                                  const MH_MidiEvent* midi_in,
                                  int num_midi_in,
                                  MH_MidiEvent* midi_out,
                                  int midi_out_capacity,
                                  int* num_midi_out,
                                  MH_SysExPool* pool)
{
    if (chain == nullptr) return 0;
    if (nframes <= 0 || nframes > chain->max_block_size) return 0;

    int num_plugins = static_cast<int>(chain->plugins.size());
    if (num_plugins == 0) return 0;

    // Initialize midi output count
    if (num_midi_out)
        *num_midi_out = 0;

    // The MIDI stream travelling down the chain. It starts as the
    // caller's input and is replaced by a plugin's own MIDI output at
    // every stage that declares producesMidi(). A stage that declares
    // none ends the stream: JUCE treats whatever is left in the buffer
    // as output, but a plugin answering producesMidi() == false has
    // stated it emits nothing, so leftovers are the input it neglected
    // to clear. Forwarding those would retrigger a downstream
    // instrument with notes the upstream one already played.
    chain->midiDropped = 0;
    const MH_MidiEvent* stream = (num_midi_in > 0) ? midi_in : nullptr;
    int stream_count = (midi_in != nullptr) ? num_midi_in : 0;
    int stage = 0;   // which midi_stage buffer currently holds the stream

    for (int i = 0; i < num_plugins; ++i)
    {
        const float* const* in_ptrs =
            (i == 0)
                ? inputs
                : const_cast<const float* const*>(chain->intermediate_ptrs[i - 1].data());
        float* const* out_ptrs =
            (i == num_plugins - 1) ? outputs : chain->intermediate_ptrs[i].data();

        // Zero-pad when this plugin reads more channels than the previous
        // stage wrote. Counts come from the cache built at construction:
        // mh_get_info locks the plugin's mutex, which the audio thread
        // must not do.
        if (i > 0)
        {
            const int prev_out_ch = chain->plugin_out_ch[i - 1];
            const int curr_in_ch = chain->plugin_in_ch[i];
            for (int ch = prev_out_ch; ch < curr_in_ch; ++ch)
            {
                std::memset(chain->intermediate_ptrs[i - 1][ch], 0,
                            sizeof(float) * nframes);
            }
        }

        const bool takes_midi = chain->plugin_accepts_midi[i] != 0 && stream_count > 0;
        const bool makes_midi = chain->plugin_produces_midi[i] != 0;

        snapshotDry(chain, i, in_ptrs, nframes);

        int result;
        int produced = 0;
        if (takes_midi || makes_midi)
        {
            // Write into the buffer the *next* stage will read from, so
            // the one being read this block stays intact.
            MH_MidiEvent* out_buf =
                makes_midi ? chain->midi_stage[stage ^ 1].data() : nullptr;
            result = mh_process_midi_io_pool(chain->plugins[i],
                                             in_ptrs, out_ptrs, nframes,
                                             takes_midi ? stream : nullptr,
                                             takes_midi ? stream_count : 0,
                                             out_buf,
                                             out_buf ? kChainMidiStageCapacity : 0,
                                             out_buf ? &produced : nullptr,
                                             pool);
            chain->midiDropped += mh_get_sysex_dropped(chain->plugins[i]);
        }
        else
        {
            result = mh_process(chain->plugins[i], in_ptrs, out_ptrs, nframes);
        }
        if (!result) return 0;
        applyMix(chain, i, out_ptrs, nframes);

        if (makes_midi)
        {
            // Lost even when the caller wants no MIDI out: a later plugin
            // never sees these events.
            chain->midiDropped += mh_get_midi_out_dropped(chain->plugins[i]);
            stage ^= 1;
            stream = chain->midi_stage[stage].data();
            stream_count = produced;
        }
        else
        {
            stream = nullptr;
            stream_count = 0;
        }
    }

    // What the chain emits is what leaves its last plugin.
    if (midi_out != nullptr && midi_out_capacity > 0 && stream_count > 0)
    {
        const int n = std::min(stream_count, midi_out_capacity);
        std::memcpy(midi_out, stream, sizeof(MH_MidiEvent) * static_cast<size_t>(n));
        if (num_midi_out)
            *num_midi_out = n;
        chain->midiDropped += stream_count - n;
    }
    return 1;
}

int mh_chain_get_latency_samples(MH_PluginChain* chain)
{
    if (chain == nullptr) return 0;

    int total_latency = 0;
    for (auto* plugin : chain->plugins)
    {
        total_latency += mh_get_latency_samples(plugin);
    }
    return total_latency;
}

int mh_chain_get_num_plugins(MH_PluginChain* chain)
{
    if (chain == nullptr) return 0;
    return static_cast<int>(chain->plugins.size());
}

MH_Plugin* mh_chain_get_plugin(MH_PluginChain* chain, int index)
{
    if (chain == nullptr) return nullptr;
    if (index < 0 || index >= static_cast<int>(chain->plugins.size())) return nullptr;
    return chain->plugins[index];
}

int mh_chain_get_num_input_channels(MH_PluginChain* chain)
{
    if (chain == nullptr) return 0;
    return chain->num_input_channels;
}

int mh_chain_get_num_output_channels(MH_PluginChain* chain)
{
    if (chain == nullptr) return 0;
    return chain->num_output_channels;
}

double mh_chain_get_sample_rate(MH_PluginChain* chain)
{
    if (chain == nullptr) return 0.0;
    return chain->sample_rate;
}

int mh_chain_get_max_block_size(MH_PluginChain* chain)
{
    if (chain == nullptr) return 0;
    return chain->max_block_size;
}

int mh_chain_reset(MH_PluginChain* chain)
{
    if (chain == nullptr) return 0;

    for (auto* plugin : chain->plugins)
    {
        if (!mh_reset(plugin))
            return 0;
    }
    return 1;
}

int mh_chain_set_non_realtime(MH_PluginChain* chain, int non_realtime)
{
    if (chain == nullptr) return 0;

    for (auto* plugin : chain->plugins)
    {
        if (!mh_set_non_realtime(plugin, non_realtime))
            return 0;
    }
    return 1;
}

int mh_chain_process_auto(MH_PluginChain* chain,
                           const float* const* inputs,
                           float* const* outputs,
                           int nframes,
                           const MH_MidiEvent* midi_in,
                           int num_midi_in,
                           MH_MidiEvent* midi_out,
                           int midi_out_capacity,
                           int* num_midi_out,
                           const MH_ChainParamChange* param_changes,
                           int num_param_changes)
{
    return mh_chain_process_auto_pool(
        chain, inputs, outputs, nframes, midi_in, num_midi_in,
        midi_out, midi_out_capacity, num_midi_out,
        param_changes, num_param_changes,
        nullptr);
}

int mh_chain_process_auto_pool(MH_PluginChain* chain,
                               const float* const* inputs,
                               float* const* outputs,
                               int nframes,
                               const MH_MidiEvent* midi_in,
                               int num_midi_in,
                               MH_MidiEvent* midi_out,
                               int midi_out_capacity,
                               int* num_midi_out,
                               const MH_ChainParamChange* param_changes,
                               int num_param_changes,
                               MH_SysExPool* pool)
{
    if (chain == nullptr) return 0;
    if (nframes <= 0 || nframes > chain->max_block_size) return 0;

    // Initialize MIDI output count
    if (num_midi_out)
        *num_midi_out = 0;

    // Fast path: no param changes, delegate directly
    if (!param_changes || num_param_changes <= 0)
    {
        return mh_chain_process_midi_io_pool(chain, inputs, outputs, nframes,
                                             midi_in, num_midi_in,
                                             midi_out, midi_out_capacity,
                                             num_midi_out, pool);
    }

    int midi_out_idx = 0;
    int current_sample = 0;
    int midi_idx = 0;
    int dropped = 0;  // chain->midiDropped is reset by each chunk's call
    int param_idx = 0;

    int in_ch = chain->num_input_channels;
    int out_ch = chain->num_output_channels;

    while (current_sample < nframes)
    {
        // Apply all parameter changes due at or before current_sample,
        // advancing param_idx past them. This must precede the chunk-boundary
        // computation below: a change due exactly at current_sample is not
        // > current_sample, so if the boundary were computed first it would
        // not bound the chunk, chunk_end would jump to nframes, and any later
        // change in this block would be silently dropped.
        while (param_idx < num_param_changes &&
               param_changes[param_idx].sample_offset <= current_sample)
        {
            const auto& pc = param_changes[param_idx];
            MH_Plugin* plugin = mh_chain_get_plugin(chain, pc.plugin_index);
            if (plugin)
            {
                // _rt, not mh_set_param: this runs on the audio thread and
                // mh_set_param takes the plugin's state mutex.
                mh_set_param_rt(plugin, pc.param_index, pc.value);
            }
            ++param_idx;
        }

        // Chunk boundary = next still-pending change's offset, or end of buffer.
        int chunk_end = nframes;
        if (param_idx < num_param_changes)
        {
            int next_change = param_changes[param_idx].sample_offset;
            if (next_change > current_sample && next_change < chunk_end)
                chunk_end = next_change;
        }

        int chunk_size = chunk_end - current_sample;
        if (chunk_size <= 0)
            break;

        // Prepare offset input/output pointers for this chunk using the
        // chain's persistent scratch vectors (no per-chunk allocation).
        // A null caller table means "silence in / discard out" per the
        // mh_process* contract; it must be propagated as a null table, not
        // as a table of null channel pointers (mh_process_midi_io branches
        // on the table, then dereferences each channel unconditionally).
        auto& chunk_inputs = chain->autoChunkIn;
        auto& chunk_outputs = chain->autoChunkOut;
        if (inputs)
            for (int ch = 0; ch < in_ch; ++ch)
                chunk_inputs[ch] = inputs[ch] + current_sample;
        if (outputs)
            for (int ch = 0; ch < out_ch; ++ch)
                chunk_outputs[ch] = outputs[ch] + current_sample;

        const float* const* chunk_in_table =
            (inputs && !chunk_inputs.empty()) ? chunk_inputs.data() : nullptr;
        float* const* chunk_out_table =
            (outputs && !chunk_outputs.empty()) ? chunk_outputs.data() : nullptr;

        // Collect MIDI events for this chunk (adjust offsets to chunk-local).
        // clear() preserves the capacity reserved at construction; events
        // past it are dropped and counted, since growing the vector would
        // allocate on the audio thread.
        auto& chunk_midi = chain->autoChunkMidiIn;
        chunk_midi.clear();
        while (midi_idx < num_midi_in)
        {
            const auto& ev = midi_in[midi_idx];
            // Clamped as mh_process_midi_io does; see mh_process_auto.
            const int at = ev.sample_offset < 0 ? 0
                         : ev.sample_offset >= nframes ? nframes - 1
                         : ev.sample_offset;
            if (at >= chunk_end)
                break;
            if (at >= current_sample)
            {
                MH_MidiEvent local_ev = ev;
                local_ev.sample_offset = at - current_sample;
                if (chunk_midi.size() < chunk_midi.capacity())
                    chunk_midi.push_back(local_ev);
                else
                    ++dropped;
            }
            ++midi_idx;
        }

        // Process chunk through the chain (persistent MIDI-out scratch).
        auto& chunk_midi_out = chain->autoChunkMidiOut;
        int chunk_num_midi_out = 0;

        int result = mh_chain_process_midi_io_pool(
            chain,
            chunk_in_table,
            chunk_out_table,
            chunk_size,
            chunk_midi.empty() ? nullptr : chunk_midi.data(),
            static_cast<int>(chunk_midi.size()),
            midi_out ? chunk_midi_out.data() : nullptr,
            midi_out ? static_cast<int>(chunk_midi_out.size()) : 0,
            midi_out ? &chunk_num_midi_out : nullptr,
            pool);

        if (!result) return 0;
        dropped += chain->midiDropped;

        // Collect MIDI output with globally-adjusted offsets
        if (midi_out && midi_out_capacity > 0)
        {
            for (int i = 0; i < chunk_num_midi_out; ++i)
            {
                if (midi_out_idx >= midi_out_capacity)
                {
                    dropped += chunk_num_midi_out - i;
                    break;
                }
                midi_out[midi_out_idx] = chunk_midi_out[i];
                midi_out[midi_out_idx].sample_offset += current_sample;
                ++midi_out_idx;
            }
        }

        current_sample = chunk_end;
    }

    // Changes at or past the block end; see mh_process_auto.
    for (; param_idx < num_param_changes; ++param_idx)
    {
        const auto& pc = param_changes[param_idx];
        if (MH_Plugin* plugin = mh_chain_get_plugin(chain, pc.plugin_index))
            mh_set_param_rt(plugin, pc.param_index, pc.value);
    }

    if (num_midi_out)
        *num_midi_out = midi_out_idx;
    chain->midiDropped = dropped;

    return 1;
}

int mh_chain_get_midi_dropped(MH_PluginChain* chain)
{
    return chain ? chain->midiDropped : 0;
}

double mh_chain_get_tail_seconds(MH_PluginChain* chain)
{
    if (chain == nullptr) return 0.0;

    // Plugins run in series, so their tails add: a 2 s delay into a 3 s
    // reverb rings for about 5 s. The max cut tail-sized renders short.
    double total = 0.0;
    for (auto* plugin : chain->plugins)
    {
        const double tail = mh_get_tail_seconds(plugin);
        if (tail > 0.0 && std::isfinite(tail))
            total += tail;
    }
    return total;
}

int mh_chain_set_mix(MH_PluginChain* chain, int plugin_index, float mix)
{
    if (chain == nullptr) return 0;
    if (plugin_index < 0 ||
        plugin_index >= static_cast<int>(chain->plugins.size()))
        return 0;
    // Eligibility: matching in/out channel counts (storage was only
    // allocated when in_ch == out_ch).
    if (chain->dry_storage[plugin_index].empty())
        return 0;
    if (mix < 0.0f) mix = 0.0f;
    if (mix > 1.0f) mix = 1.0f;
    if (mix < 1.0f)
    {
        // An undelayed dry path comb-filtered against a plugin's latency, and
        // the chain's reported latency ignored the mix. The line is published
        // before the mix, and never replaced.
        if (mh_get_latency_samples(chain->plugins[plugin_index]) > chain->max_dry_delay)
            return 0;
        if (!chain->dry_delay[plugin_index].load())
        {
            auto* d = new DryDelay(chain->plugin_in_ch[plugin_index],
                                   chain->max_dry_delay + chain->max_block_size);
            DryDelay* none = nullptr;
            if (!chain->dry_delay[plugin_index].compare_exchange_strong(none, d))
                delete d;
        }
    }
    chain->mixes[plugin_index] = mix;
    return 1;
}

float mh_chain_get_mix(MH_PluginChain* chain, int plugin_index)
{
    if (chain == nullptr) return -1.0f;
    if (plugin_index < 0 ||
        plugin_index >= static_cast<int>(chain->plugins.size()))
        return -1.0f;
    return chain->mixes[plugin_index];
}
