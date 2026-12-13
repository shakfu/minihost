// project.cpp -- see project.h for the design.

#include "project.h"

#include "chain_library.h"
#include "minihost_audiofile.h"
#include "node_registry.h"
#include "sequencer.h"

#include "MidiFile.h"   // smf::MidiFile (projects/midifile)

#include <juce_core/juce_core.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace minihost_desktop::project {

bool readMidiFileEvents(const juce::File& midi_file, double sample_rate,
                        std::vector<MH_MidiEvent>& out,
                        std::vector<std::vector<unsigned char>>* sysex)
{
    out.clear();
    if (sysex) sysex->clear();
    smf::MidiFile mf;
    if (! mf.read(midi_file.getFullPathName().toStdString()))
        return false;
    mf.doTimeAnalysis();   // populate MidiEvent::seconds from the tempo map

    // Python's order: tracks in file order, then a stable sort by tick and
    // then by sample. Equal to one stable sort on (sample, tick).
    struct Timed { int tick; MH_MidiEvent ev; };
    std::vector<Timed> timed;
    for (int t = 0; t < mf.getTrackCount(); ++t)
    {
        auto& track = mf[t];
        for (int i = 0; i < track.getEventCount(); ++i)
        {
            auto& ev = track[i];
            if (ev.size() < 1) continue;
            const int status = ev[0];
            // Truncate to match Python's int(seconds * sample_rate).
            const int offset = (int) (ev.seconds * sample_rate);
            // A complete SysEx message, as Python's MidiFile reads it.
            if (status == 0xF0 && sysex && ev.size() >= 2 && ev[ev.size() - 1] == 0xF7
                && sysex->size() < (size_t) MH_SYSEX_MAX_MESSAGES)
            {
                timed.push_back({ ev.tick, mh_sysex_event(offset, (int) sysex->size()) });
                sysex->emplace_back(ev.begin(), ev.end());
                continue;
            }
            // Keep channel-voice messages (0x80..0xEF); drop meta / other
            // system (0xF0..0xFF) and running-status stragglers.
            if ((status & 0x80) == 0 || (status & 0xF0) == 0xF0) continue;
            MH_MidiEvent e{};
            e.sample_offset = offset;
            e.status = (unsigned char) status;
            e.data1  = ev.size() > 1 ? (unsigned char) ev[1] : 0;
            e.data2  = ev.size() > 2 ? (unsigned char) ev[2] : 0;
            timed.push_back({ ev.tick, e });
        }
    }
    std::stable_sort(timed.begin(), timed.end(),
                     [](const Timed& a, const Timed& b) {
                         if (a.ev.sample_offset != b.ev.sample_offset)
                             return a.ev.sample_offset < b.ev.sample_offset;
                         return a.tick < b.tick;
                     });
    out.reserve(timed.size());
    for (const auto& t : timed) out.push_back(t.ev);
    return true;
}


namespace {

constexpr int kSchemaVersion = 1;

[[noreturn]] void throwErr(const juce::String& msg)
{
    throw ProjectError(msg.toStdString());
}

juce::var requireField(const juce::var& obj, const juce::String& key)
{
    if (!obj.isObject() || !obj.getDynamicObject()->hasProperty(key))
        throwErr("missing required field: " + key);
    return obj.getDynamicObject()->getProperty(key);
}

int requireInt(const juce::var& obj, const juce::String& key)
{
    auto v = requireField(obj, key);
    if (!v.isInt() && !v.isInt64() && !v.isDouble())
        throwErr("field " + key + " must be a number");
    return (int) v;
}

double requireDouble(const juce::var& obj, const juce::String& key)
{
    auto v = requireField(obj, key);
    if (!v.isInt() && !v.isInt64() && !v.isDouble())
        throwErr("field " + key + " must be a number");
    return (double) v;
}

juce::String requireString(const juce::var& obj, const juce::String& key)
{
    auto v = requireField(obj, key);
    if (!v.isString()) throwErr("field " + key + " must be a string");
    return v.toString();
}

juce::Array<juce::var> requireArray(const juce::var& obj,
                                    const juce::String& key)
{
    auto v = requireField(obj, key);
    if (!v.isArray()) throwErr("field " + key + " must be an array");
    return *v.getArray();
}

bool decodeBase64(const juce::String& b64, juce::MemoryBlock& out)
{
    juce::MemoryOutputStream stream(out, /*appendToExistingBlockContents=*/false);
    return juce::Base64::convertFromBase64(stream, b64);
}

// De-interleave [frames*channels] into planar contiguous storage:
// channel 0's `frames` samples first, then channel 1's, ...
void deinterleave(const float* src, int channels, int frames,
                  std::vector<float>& dst)
{
    dst.assign((size_t) channels * (size_t) frames, 0.0f);
    for (int c = 0; c < channels; ++c)
    {
        float* d = dst.data() + (size_t) c * frames;
        const float* s = src + c;
        for (int i = 0; i < frames; ++i)
            d[i] = s[i * channels];
    }
}

// Interleave planar [channels][frames] into a contiguous [frames*channels]
// buffer suitable for mh_audio_write.
void interleave(const std::vector<std::vector<float>>& planar,
                int frames, std::vector<float>& dst)
{
    const int channels = (int) planar.size();
    dst.assign((size_t) channels * (size_t) frames, 0.0f);
    for (int c = 0; c < channels; ++c)
        for (int i = 0; i < frames; ++i)
            dst[(size_t) i * channels + c] = planar[(size_t) c][(size_t) i];
}

} // namespace

int resampleQualityFromName(const juce::String& name)
{
    if (name == "best")    return MH_RESAMPLE_BEST;
    if (name == "medium")  return MH_RESAMPLE_MEDIUM;
    if (name == "fastest") return MH_RESAMPLE_FASTEST;
    return -1;
}

LoadedProject::ScopeState::ScopeState(int ch, int frames)
    : channels(ch), bin_frames(std::max(1, frames)),
      lo((size_t) ch, 0.0f), hi((size_t) ch, 0.0f),
      bins((size_t) kCapacity * (size_t) ch * 2, 0.0f)
{
}

void LoadedProject::updateScopes(float* const* const* out_buffers, int nframes)
{
    for (size_t k = 0; k < scope_states.size(); ++k)
    {
        auto& st = *scope_states[k];
        float* const* chans = out_buffers[(size_t) scope_buffer_indices[k]];
        for (int i = 0; i < nframes; ++i)
        {
            for (int c = 0; c < st.channels; ++c)
            {
                const float x = chans[c][i];
                if (st.filled == 0) { st.lo[(size_t) c] = x; st.hi[(size_t) c] = x; }
                else
                {
                    st.lo[(size_t) c] = std::min(st.lo[(size_t) c], x);
                    st.hi[(size_t) c] = std::max(st.hi[(size_t) c], x);
                }
            }
            if (++st.filled < st.bin_frames) continue;
            st.filled = 0;
            const auto w = st.fifo.write(1);
            if (w.blockSize1 == 0) continue;   // GUI behind: drop the bin
            float* dst = st.bins.data() + (size_t) w.startIndex1 * (size_t) st.channels * 2;
            for (int c = 0; c < st.channels; ++c)
            {
                dst[2 * c]     = st.lo[(size_t) c];
                dst[2 * c + 1] = st.hi[(size_t) c];
            }
        }
    }
}

void LoadedProject::updateMonitors(long long pos)
{
    for (size_t k = 0; k < monitor_states.size(); ++k)
    {
        auto& st = *monitor_states[k];
        int count = 0;
        mh_graph_get_midi_output_events(graph->handle(), monitor_node_ids[k],
                                        monitor_scratch.data(),
                                        (int) monitor_scratch.size(), &count);
        const int n = std::min(count, (int) monitor_scratch.size());
        st.total.fetch_add(count, std::memory_order_relaxed);
        const auto w = st.fifo.write(n);
        int src = 0;
        auto put = [&](int start, int size) {
            for (int j = 0; j < size; ++j, ++src)
            {
                const auto& e = monitor_scratch[(size_t) src];
                st.events[(size_t) (start + j)] = { pos + e.sample_offset,
                    e.status, e.data1, e.data2 };
            }
        };
        put(w.startIndex1, w.blockSize1);
        put(w.startIndex2, w.blockSize2);
    }
}

void LoadedProject::updateMeters(float* const* const* out_buffers, int nframes)
{
    for (size_t m = 0; m < meter_states.size(); ++m)
    {
        const int buf_i = meter_buffer_indices[m];
        auto* state = meter_states[m].get();
        float* const* chans = out_buffers[(size_t) buf_i];
        const int n_ch = (int) state->peak.size();
        for (int c = 0; c < n_ch; ++c)
        {
            const float* src = chans[c];
            float peak = 0.0f;
            for (int i = 0; i < nframes; ++i)
            {
                const float a = std::fabs(src[i]);
                if (a > peak) peak = a;
            }
            state->peak[(size_t) c].store(peak, std::memory_order_relaxed);
            auto& held = state->held[(size_t) c];
            float prev = held.load(std::memory_order_relaxed);
            while (peak > prev
                   && !held.compare_exchange_weak(prev, peak, std::memory_order_relaxed)) {}
        }
    }
}

namespace {
// Calls seg(start_sample, local_offset, length) for each part of the block
// [pos, pos + n), continuing from the loop start where it reaches the loop
// end, as collectTransportMidi in live.cpp does.
template <class Seg>
void forEachLoopSegment(long long pos, int n, const LoopSpan& loop,
                        Seg&& seg)
{
    const bool on = loop.on && loop.end > loop.start;
    if (on && pos >= loop.end)
        pos = loop.start + (pos - loop.start) % (loop.end - loop.start);
    int local = 0;
    while (local < n)
    {
        int len = n - local;
        const bool wraps = on && pos + len >= loop.end;
        if (wraps) len = (int) (loop.end - pos);
        seg(pos, local, len);
        local += len;
        if (!wraps) break;
        pos = loop.start;
    }
}
} // namespace

std::vector<std::pair<long long, double>>
expandAutomation(const std::vector<std::pair<double, double>>& points, double sample_rate)
{
    std::vector<std::pair<long long, double>> at, out;
    for (const auto& [t, v] : points) at.emplace_back(std::llround(t * sample_rate), v);
    if (at.empty()) return out;
    if (at[0].first > 0) out.emplace_back(0, at[0].second);
    for (size_t i = 0; i < at.size(); ++i)
    {
        const auto [s0, v0] = at[i];
        if (i + 1 == at.size()) { out.emplace_back(s0, v0); break; }
        const auto [s1, v1] = at[i + 1];
        for (long long s = s0; s < s1; s += kAutomationStep)
            out.emplace_back(s, v0 + (v1 - v0) * (double) (s - s0) / (double) (s1 - s0));
    }
    return out;
}

void LoadedProject::stageAutomation(long long pos, int n, LoopSpan loop, bool resend)
{
    for (auto& a : automation)
    {
        a.scratch.clear();
        auto push = [&a](int off, int param, float v) {
            if (a.scratch.size() < a.scratch.capacity())
                a.scratch.push_back({ off, param, v });
        };
        forEachLoopSegment(pos, n, loop, [&](long long s0, int local, int len) {
            for (const auto& lane : a.lanes)
            {
                const auto& sm = lane.samples;
                const auto lo = std::lower_bound(sm.begin(), sm.end(), s0);
                const auto hi = std::lower_bound(lo, sm.end(), s0 + len);
                // The value in effect at s0, unless a change lands there.
                if ((local > 0 || resend) && lo != sm.begin() && (lo == sm.end() || *lo != s0))
                    push(local, lane.param, lane.values[(size_t) (lo - sm.begin() - 1)]);
                for (auto it = lo; it != hi; ++it)
                    push(local + (int) (*it - s0), lane.param,
                         lane.values[(size_t) (it - sm.begin())]);
            }
        });
        // Stable insertion sort by offset: std::stable_sort may allocate.
        for (size_t i = 1; i < a.scratch.size(); ++i)
            for (size_t j = i; j > 0 && a.scratch[j - 1].sample_offset > a.scratch[j].sample_offset; --j)
                std::swap(a.scratch[j - 1], a.scratch[j]);
        if (!a.scratch.empty())
            mh_graph_set_node_automation(graph->handle(), a.node,
                                         a.scratch.data(), (int) a.scratch.size());
    }
}

void LoadedProject::renderMetronomes(std::vector<std::vector<float>>& planar_inputs,
                                     int block_size,
                                     int nframes,
                                     long long pos_samples,
                                     double sr, double bpm, bool playing,
                                     LoopSpan loop)
{
    if (metronome_buffer_indices.empty()) return;
    const double samples_per_beat = (bpm > 0.0)
        ? sr * 60.0 / bpm : 0.0;

    for (size_t m = 0; m < metronome_buffer_indices.size(); ++m)
    {
        const int buf_i = metronome_buffer_indices[m];
        const auto& spec = doc.metronomes[m];
        auto& st = metronome_states[m];
        float* base = planar_inputs[(size_t) buf_i].data();
        auto chan = [&](int c) -> float* {
            return base + (size_t) c * (size_t) block_size;
        };

        // Always zero-fill first; clicks paint over silence.
        for (int c = 0; c < spec.channels; ++c)
            std::memset(chan(c), 0, (size_t) nframes * sizeof(float));

        if (!playing || samples_per_beat <= 0.0)
        {
            st.phase_samples = -1;
            continue;
        }

        // Click envelope parameters (sample-accurate).
        const double  decay_samples = (double) spec.decay_ms * 0.001 * sr;
        const double  w_rad         = 2.0 * 3.14159265358979323846
                                          * (double) spec.freq_hz / sr;
        const int     click_len     = (int) std::ceil(decay_samples * 6.0);
        const float   gain          = spec.gain;

        auto render_click = [&](int start_off, int sample_in_click_start) {
            const int end = std::min(nframes, start_off + click_len
                                              - sample_in_click_start);
            for (int i = start_off; i < end; ++i)
            {
                const int k = sample_in_click_start + (i - start_off);
                const float env = (float) std::exp(-(double) k / decay_samples);
                const float v   = gain * env
                    * (float) std::sin(w_rad * (double) k);
                for (int c = 0; c < spec.channels; ++c)
                    chan(c)[i] += v;
            }
            // Return how many samples of click remain after the block.
            const int produced = end - start_off;
            const int total_consumed = sample_in_click_start + produced;
            if (total_consumed >= click_len) return -1;
            // If we ran out of block before the click finished, carry
            // its phase forward.
            return total_consumed;
        };

        // 1. Continue any click in flight from a previous block.
        if (st.phase_samples >= 0)
            st.phase_samples = render_click(0, st.phase_samples);

        // 2. Find beat onsets that fall within this block and start
        //    clicks at them, per loop segment. 64-bit math throughout.
        forEachLoopSegment(pos_samples, nframes, loop,
            [&](long long seg_pos, int local, int len) {
                const long long first_beat_idx = (long long) std::ceil(
                    (double) seg_pos / samples_per_beat);
                for (long long b = first_beat_idx; ; ++b)
                {
                    const long long beat_pos
                        = (long long) std::llround((double) b * samples_per_beat);
                    const long long off = beat_pos - seg_pos;
                    if (off < 0)     continue;
                    if (off >= len)  break;
                    // Starting a new click overrides any in-flight one
                    // (rare unless decay_ms approaches samples_per_beat).
                    st.phase_samples = render_click(local + (int) off, 0);
                }
            });
    }
}

void LoadedProject::stageMidiClocks(MH_PluginGraph* g_handle,
                                    int nframes,
                                    long long pos_samples,
                                    double sr, double bpm, bool playing,
                                    bool restarted, LoopSpan loop)
{
    if (midi_clock_node_ids.empty()) return;
    const double samples_per_tick = (bpm > 0.0)
        ? sr * 60.0 / (bpm * 24.0) : 0.0;

    for (size_t m = 0; m < midi_clock_node_ids.size(); ++m)
    {
        auto& buf  = midi_clock_event_buffers[m];
        auto& st   = midi_clock_states[m];
        buf.clear();

        // Transport-edge events: Start (0xFA) on rising edge,
        // Stop (0xFC) on falling edge. Sample offset 0.
        if (restarted && st.was_playing)
        {
            MH_MidiEvent e{}; e.sample_offset = 0; e.status = 0xFC;
            buf.push_back(e);
            st.was_playing = false;   // the Start below follows
        }
        if (playing && !st.was_playing)
        {
            MH_MidiEvent e{}; e.sample_offset = 0; e.status = 0xFA;
            buf.push_back(e);
        }
        else if (!playing && st.was_playing)
        {
            MH_MidiEvent e{}; e.sample_offset = 0; e.status = 0xFC;
            buf.push_back(e);
        }
        const bool continuing = playing && st.was_playing && !restarted;
        st.was_playing = playing;
        if (!playing) { st.next_pos = -1; }

        // 24-PPQN clock ticks while playing, per loop segment. A segment
        // that does not start where the last one ended is a jump: a Song
        // Position Pointer (16th notes since 0) tells the receiver.
        if (playing && samples_per_tick > 0.0)
        {
            bool first = true;
            forEachLoopSegment(pos_samples, nframes, loop,
                [&](long long seg_pos, int local, int len) {
                    const bool jumped = st.next_pos >= 0 && seg_pos != st.next_pos
                                        && (continuing || !first);
                    first = false;
                    st.next_pos = seg_pos + len;
                    if (jumped && buf.size() < buf.capacity())
                    {
                        const long long sixteenths = (long long) std::floor(
                            (double) seg_pos * 4.0 * bpm / (60.0 * sr));
                        const int spp = (int) std::clamp(sixteenths, 0LL, 16383LL);
                        MH_MidiEvent e{};
                        e.sample_offset = local;
                        e.status = 0xF2;
                        e.data1  = (unsigned char) (spp & 0x7F);
                        e.data2  = (unsigned char) ((spp >> 7) & 0x7F);
                        buf.push_back(e);
                    }
                    const long long first_tick = (long long) std::ceil(
                        (double) seg_pos / samples_per_tick);
                    for (long long t = first_tick; ; ++t)
                    {
                        const long long tick_pos = (long long) std::llround(
                            (double) t * samples_per_tick);
                        const long long off = tick_pos - seg_pos;
                        if (off < 0)    continue;
                        if (off >= len) break;
                        if (buf.size() == buf.capacity()) break;   // never reallocate
                        MH_MidiEvent e{};
                        e.sample_offset = local + (int) off;
                        e.status        = 0xF8;
                        buf.push_back(e);
                    }
                });
        }

        mh_graph_set_midi_input_events(
            g_handle, midi_clock_node_ids[m],
            buf.empty() ? nullptr : buf.data(),
            (int) buf.size());
    }
}

void LoadedProject::stageSysEx(const FileMidiInput& fmi, MH_MidiEvent* begin,
                               MH_MidiEvent* end) const
{
    for (MH_MidiEvent* e = begin; e != end; ++e)
    {
        const int file_index = mh_sysex_event_index(e);
        if (file_index < 0) continue;
        const auto& msg = fmi.sysex[(size_t) file_index];
        const int index = mh_sysex_pool_add(sysex_pool, msg.data(), (int) msg.size());
        if (index < 0)
            e->status = 0;
        else
            *e = mh_sysex_event(e->sample_offset, index);
    }
}

LoadedProject::~LoadedProject()
{
    // Destroy the graph first so its plugin-node references release
    // before the underlying MH_Plugin* instances get mh_close'd.
    graph.reset();
    mh_sysex_pool_free(sysex_pool);
    for (MH_Plugin* p : plugins) if (p) mh_close(p);
    plugins.clear();
}

ProjectDocument parseProjectFile(const juce::File& path)
{
    if (!path.existsAsFile())
        throw ProjectError(("project file not found: "
                            + path.getFullPathName()).toStdString());

    juce::var doc;
    {
        auto parsed = juce::JSON::parse(path);
        if (parsed.isVoid())
            throwErr("invalid JSON in " + path.getFullPathName());
        doc = parsed;
    }
    return parseProject(doc, path.getParentDirectory());
}

ProjectDocument parseProject(const juce::var& doc, const juce::File& project_dir,
                             bool require_output)
{
    if (!doc.isObject())
        throwErr("project root must be an object");

    const int version = requireInt(doc, "minihost_project_version");
    if (version != kSchemaVersion)
        throwErr("unsupported project version "
                 + juce::String(version)
                 + " (this build understands version "
                 + juce::String(kSchemaVersion) + ")");

    // Bounds as in the Python loader. block_size <= 0 never advanced the
    // render loop, and an unchecked duration overflowed its frame count.
    ProjectDocument out;
    const double sr = requireDouble(doc, "sample_rate");
    if (!(std::isfinite(sr) && sr > 0.0 && sr <= (double) INT_MAX))
        throwErr("sample_rate must be positive, got " + juce::String(sr));
    out.sample_rate = (int) sr;
    if (out.sample_rate <= 0)
        throwErr("sample_rate must be positive, got " + juce::String(sr));
    out.block_size  = requireInt(doc, "block_size");
    if (out.block_size < 1)
        throwErr("field block_size must be >= 1, got " + juce::String(out.block_size));
    if (doc.getDynamicObject()->hasProperty("duration_seconds"))
    {
        auto v = doc["duration_seconds"];
        if (!v.isVoid())
        {
            if (!v.isInt() && !v.isInt64() && !v.isDouble())
                throwErr("duration_seconds must be a number");
            const double d = (double) v;
            if (!(std::isfinite(d) && d >= 0.0))
                throwErr("duration_seconds must be non-negative, got " + juce::String(d));
            if (d * (double) out.sample_rate >= (double) INT_MAX)
                throwErr("duration_seconds is too long for the sample rate");
            out.duration_seconds = d;
        }
    }
    if (doc.getDynamicObject()->hasProperty("bpm"))
    {
        const double bpm = (double) doc["bpm"];
        if (!(bpm > 0.0 && bpm < 1000.0))
            throwErr("bpm must be in (0, 1000)");
        out.bpm = bpm;
    }

    std::unordered_set<std::string> ids;
    auto nodes = requireArray(doc, "nodes");
    auto edges = requireArray(doc, "edges");
    chains::expand(nodes, edges, out.chains);
    for (const auto& n : nodes)
    {
        if (!n.isObject()) throwErr("node entry must be an object");
        const auto id   = requireString(n, "id");
        const auto kind = requireString(n, "kind");
        if (!ids.insert(id.toStdString()).second)
            throwErr("duplicate node id: " + id);

        const auto* entry = findKind(kind);
        if (entry != nullptr)
        {
            try {
                entry->parse(n, id, out, project_dir);
            } catch (const ProjectError& e) {
                // Re-prepend the kind so error messages remain
                // localizable to the failing node.
                throw ProjectError(
                    (kind + " " + id + ": " + e.what()).toStdString());
            }
        }
        else
        {
            throwErr("unknown node kind: " + kind);
        }
    }

    // Counts as in the Python loader; a channel count of 0 or less made
    // graph buffers of no size, and a large negative one huge ones.
    auto atLeast = [](const juce::String& what, const juce::String& id,
                      const char* field, int v, int min) {
        if (v < min)
            throwErr(what + " " + id + ": " + field + " must be >= "
                     + juce::String(min) + ", got " + juce::String(v));
    };
    for (const auto& n : out.inputs)         atLeast("input", n.id, "channels", n.channels, 1);
    for (const auto& n : out.outputs)        atLeast("output", n.id, "channels", n.channels, 1);
    for (const auto& n : out.device_inputs)  atLeast("device_input", n.id, "channels", n.channels, 1);
    for (const auto& n : out.device_outputs) atLeast("device_output", n.id, "channels", n.channels, 1);
    for (const auto& n : out.meters)         atLeast("meter", n.id, "channels", n.channels, 1);
    for (const auto& n : out.scopes)         atLeast("scope", n.id, "channels", n.channels, 1);
    for (const auto& n : out.gains)          atLeast("gain", n.id, "channels", n.channels, 1);
    for (const auto& n : out.buses)          atLeast("bus", n.id, "channels", n.channels, 1);
    for (const auto& n : out.audio_inlets)   atLeast("audio_inlet", n.id, "channels", n.channels, 1);
    for (const auto& n : out.audio_outlets)  atLeast("audio_outlet", n.id, "channels", n.channels, 1);
    for (const auto& n : out.metronomes)     atLeast("metronome", n.id, "channels", n.channels, 1);
    for (const auto& n : out.delays)         atLeast("delay", n.id, "channels", n.channels, 1);
    for (const auto& n : out.test_signals)   atLeast("test_signal", n.id, "channels", n.channels, 1);
    for (const auto& n : out.mixes)
    {
        atLeast("mix", n.id, "channels", n.channels, 1);
        atLeast("mix", n.id, "num_inputs", n.num_inputs, 0);
    }
    for (const auto& n : out.pick_channels)
    {
        atLeast("pick_channel", n.id, "in_channels", n.in_channels, 1);
        atLeast("pick_channel", n.id, "channel_index", n.channel_index, 0);
    }
    for (const auto& n : out.merge_channels)
        atLeast("merge_channels", n.id, "out_channels", n.out_channels, 1);
    for (const auto& n : out.midi_merges)
        atLeast("midi_merge", n.id, "num_inputs", n.num_inputs, 0);

    // Project must have at least one audio destination. File renders
    // require an OutputNodeSpec (file sink); live playback can use
    // a DeviceOutputNodeSpec instead. The stricter file-render
    // requirement is checked separately in renderProject.
    if (require_output && out.outputs.empty() && out.device_outputs.empty())
        throwErr("project has no output nodes "
                 "(needs at least one file 'output' or 'device_output')");

    for (const auto& e : edges)
    {
        if (!e.isObject()) throwErr("edge entry must be an object");
        EdgeSpec es;
        es.src      = requireString(e, "src");
        es.dst      = requireString(e, "dst");
        if (e.getDynamicObject()->hasProperty("dst_port"))
        {
            const auto port = e["dst_port"];
            if (!(port.isInt() || port.isInt64()) || (juce::int64) port < 0
                || (juce::int64) port > INT_MAX)
                throwErr("edge " + es.src + " -> " + es.dst
                         + ": dst_port must be a non-negative integer");
            es.dst_port = (int) port;
        }
        if (e.getDynamicObject()->hasProperty("kind"))
        {
            const auto k = e["kind"].toString();
            if      (k == "audio") es.kind = EdgeKind::Audio;
            else if (k == "midi")  es.kind = EdgeKind::Midi;
            else throwErr("edge kind must be \"audio\" or \"midi\": "
                           + k);
        }
        out.edges.push_back(std::move(es));
    }

    // Optional parameter automation; checked as _automation.parse does.
    if (doc.getDynamicObject()->hasProperty("automation"))
    {
        const auto* lanes = doc["automation"].getArray();
        if (lanes == nullptr) throwErr("automation must be a list");
        for (int i = 0; i < lanes->size(); ++i)
        {
            const auto& item = (*lanes)[i];
            const auto where = "automation[" + juce::String(i) + "]";
            if (!item.isObject()) throwErr(where + " must be an object");
            AutomationLane lane;
            lane.node = item["node"].toString();
            const bool is_plugin = item["node"].isString()
                && std::any_of(out.plugins.begin(), out.plugins.end(),
                               [&](const PluginNodeSpec& p) { return p.id == lane.node; });
            if (!is_plugin)
                throwErr(where + ": node '" + lane.node + "' is not a plugin node");
            lane.param = item["param"];
            if (!(lane.param.isInt() || lane.param.isInt64() || lane.param.isString()))
                throwErr(where + ": param must be an index or a name");
            if (!lane.param.isString() && (juce::int64) lane.param < 0)
                throwErr(where + ": param index must be >= 0");
            const auto* points = item["points"].getArray();
            if (points == nullptr || points->isEmpty())
                throwErr(where + ": points must be a non-empty list");
            for (const auto& p : *points)
            {
                const auto* tv = p.getArray();
                auto number = [](const juce::var& v) {
                    return (v.isInt() || v.isInt64() || v.isDouble())
                        && std::isfinite((double) v);
                };
                if (tv == nullptr || tv->size() != 2 || !number((*tv)[0]) || !number((*tv)[1]))
                    throwErr(where + ": each point must be [seconds, value]");
                const double t = (double) (*tv)[0], v = (double) (*tv)[1];
                if (t < 0.0) throwErr(where + ": point time must be >= 0");
                if (v < 0.0 || v > 1.0) throwErr(where + ": point value must be in [0, 1]");
                lane.points.emplace_back(t, v);
            }
            std::stable_sort(lane.points.begin(), lane.points.end(),
                             [](const auto& a, const auto& b) { return a.first < b.first; });
            out.automation.push_back(std::move(lane));
        }
    }

    // Optional canvas layout. Entries for unknown ids are silently
    // dropped (defensive: hand-edited files, schema drift).
    if (doc.getDynamicObject()->hasProperty("layout"))
    {
        auto layout_var = doc["layout"];
        if (layout_var.isObject())
        {
            std::unordered_set<std::string> known;
            for (const auto& entry : nodeRegistry())
            {
                const int c = entry.count(out);
                for (int k = 0; k < c; ++k)
                    known.insert(entry.id_at(out, k).toStdString());
            }
            for (const auto& c : out.chains)  // a chain's box
                known.insert(c.id.toStdString());

            auto* dyn = layout_var.getDynamicObject();
            for (const auto& kv : dyn->getProperties())
            {
                const std::string nid = kv.name.toString().toStdString();
                if (known.find(nid) == known.end()) continue;
                if (!kv.value.isObject()) continue;
                auto pos = kv.value;
                if (!pos.getDynamicObject()->hasProperty("x")) continue;
                if (!pos.getDynamicObject()->hasProperty("y")) continue;
                NodePosition p;
                p.x = (float) (double) pos["x"];
                p.y = (float) (double) pos["y"];
                // Optional size; a bad one falls back to the default.
                const double w = pos.getProperty("w", 0.0), h = pos.getProperty("h", 0.0);
                if (std::isfinite(w) && std::isfinite(h) && w > 0.0 && h > 0.0)
                {
                    p.w = (float) w;
                    p.h = (float) h;
                }
                out.layout[nid] = p;
            }
        }
    }

    return out;
}

juce::String serializeProject(const ProjectDocument& doc, const juce::File& base_dir)
{
    auto* root = new juce::DynamicObject();
    root->setProperty("minihost_project_version", kSchemaVersion);
    root->setProperty("sample_rate", doc.sample_rate);
    root->setProperty("block_size",  doc.block_size);
    if (doc.duration_seconds.has_value())
        root->setProperty("duration_seconds", *doc.duration_seconds);
    if (doc.bpm.has_value())
        root->setProperty("bpm", *doc.bpm);

    juce::Array<juce::var> nodes;
    NodeKindEntry::PushNodeFn pushNode =
        [&](juce::DynamicObject* obj, const juce::String& kind,
            const juce::String& id) {
            obj->setProperty("id",   id);
            obj->setProperty("kind", kind);
            nodes.add(juce::var(obj));
        };
    for (const auto& entry : nodeRegistry())
        entry.serialize_all(doc, pushNode);
    // A file inside base_dir is written relative to it, with '/' on every
    // OS, so the project folder can move. Others stay absolute: a relative
    // path out of the folder works only from where it was saved.
    if (base_dir != juce::File())
        for (auto& n : nodes)
            for (const char* key : { "source", "sink", "path" })
            {
                auto* o = n.getDynamicObject();
                if (o == nullptr || !o->hasProperty(key)) continue;
                const juce::File f(o->getProperty(key).toString());
                if (f.isAChildOf(base_dir))
                    o->setProperty(key, f.getRelativePathFrom(base_dir)
                                            .replaceCharacter('\\', '/'));
            }

    juce::Array<juce::var> edges;
    for (const auto& e : doc.edges)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty("src", e.src);
        o->setProperty("dst", e.dst);
        if (e.kind == EdgeKind::Midi)
        {
            o->setProperty("kind", juce::String("midi"));
            // dst_port is meaningful for MIDI edges only when the
            // dst is a midi_merge. Emit it whenever non-zero.
            if (e.dst_port != 0)
                o->setProperty("dst_port", e.dst_port);
        }
        else
        {
            // Audio is the default; emit dst_port only.
            o->setProperty("dst_port", e.dst_port);
        }
        edges.add(juce::var(o));
    }
    chains::fold(nodes, edges, doc.chains, doc.layout);
    root->setProperty("nodes", nodes);
    root->setProperty("edges", edges);

    if (!doc.automation.empty())
    {
        juce::Array<juce::var> lanes;
        for (const auto& lane : doc.automation)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("node", lane.node);
            o->setProperty("param", lane.param);
            juce::Array<juce::var> points;
            for (const auto& [t, v] : lane.points)
                points.add(juce::Array<juce::var>{ t, v });
            o->setProperty("points", points);
            lanes.add(juce::var(o));
        }
        root->setProperty("automation", lanes);
    }

    if (!doc.layout.empty())
    {
        auto* layout = new juce::DynamicObject();
        for (const auto& kv : doc.layout)
        {
            auto* pos = new juce::DynamicObject();
            pos->setProperty("x", (double) kv.second.x);
            pos->setProperty("y", (double) kv.second.y);
            if (kv.second.w > 0.0f && kv.second.h > 0.0f)
            {
                pos->setProperty("w", (double) kv.second.w);
                pos->setProperty("h", (double) kv.second.h);
            }
            layout->setProperty(juce::String(kv.first), juce::var(pos));
        }
        root->setProperty("layout", juce::var(layout));
    }

    return juce::JSON::toString(juce::var(root), /*allOnOneLine=*/false);
}

juce::String liveTopologyFingerprint(const ProjectDocument& doc)
{
    ProjectDocument stripped = doc;
    stripped.layout.clear();
    for (auto& s : stripped.sequencers) s.params = SequencerParams{};
    // Lanes, names and channel apply live (LiveEngine::updateStepSequencer).
    for (auto& s : stripped.step_sequencers) { s.lanes = { SequencerParams{} }; s.names = { {} }; s.channel = 1; }
    for (auto& p : stripped.plugins)    p.state_b64.clear();
    stripped.bpm.reset();
    return serializeProject(stripped);
}

void saveProjectFile(const juce::File& path, const ProjectDocument& doc)
{
    const juce::String text = serializeProject(doc, path.getParentDirectory());

    // replaceWithText ignores a failed write and moveFileTo deletes the
    // target before renaming, so a full disk or a crash could lose the file.
    // Check the write, flush to disk, then rename over the target.
    juce::File tmp = path.getSiblingFile(path.getFileName() + ".tmp");
    tmp.deleteFile();  // FileOutputStream appends to an existing file
    {
        juce::FileOutputStream out(tmp);
        const bool wrote = out.openedOk()
            && out.writeText(text + "\n", false, false, nullptr);
        if (wrote) out.flush();
        if (!wrote || out.getStatus().failed())
        {
            const auto why = out.getStatus().getErrorMessage();
            tmp.deleteFile();
            throw ProjectError("failed to write " + tmp.getFullPathName().toStdString()
                               + (why.isNotEmpty() ? ": " + why.toStdString() : ""));
        }
    }
    if (!tmp.replaceFileIn(path))
    {
        tmp.deleteFile();
        throw ProjectError("failed to rename tmp file to "
                           + path.getFullPathName().toStdString());
    }
}

std::unique_ptr<LoadedProject> loadProject(const juce::File& path)
{
    return loadProject(parseProjectFile(path));
}

std::unique_ptr<LoadedProject> loadProject(ProjectDocument document)
{
    auto loaded = std::make_unique<LoadedProject>();
    loaded->doc = std::move(document);
    auto& doc = loaded->doc;

    // A port only connects a chain to the outside.
    auto inChain = [&doc](const juce::String& id) {
        return std::any_of(doc.chains.begin(), doc.chains.end(), [&](const ChainSpec& c) {
            return id.startsWith(c.id + "/") && !id.substring(c.id.length() + 1).contains("/");
        });
    };
    auto check = [&](const auto& ports, const char* kind) {
        for (const auto& p : ports)
            if (!inChain(p.id)) throwErr(kind + (" " + p.id) + " is outside a chain");
    };
    check(doc.audio_inlets, "audio_inlet");
    check(doc.audio_outlets, "audio_outlet");
    check(doc.midi_inlets, "midi_inlet");
    check(doc.midi_outlets, "midi_outlet");

    // Read input audio.
    for (auto& in : doc.inputs)
    {
        if (!in.source.existsAsFile())
            throwErr("input source not found: " + in.source.getFullPathName());
        char err[256] = {0};
        MH_AudioData* ad = mh_audio_read(in.source.getFullPathName().toRawUTF8(),
                                         err, sizeof(err));
        if (!ad)
            throwErr("failed to read " + in.source.getFullPathName()
                     + ": " + juce::String(static_cast<const char*>(err)));
        struct Guard { MH_AudioData* p; ~Guard() { if (p) mh_audio_data_free(p); } } g{ad};

        // `use` points at whichever buffer feeds the graph: the decoded
        // file, or a resampled copy when the rate mismatches and the
        // input opted in. resampled (if created) is freed by g2.
        MH_AudioData* use = ad;
        struct Guard2 { MH_AudioData* p; ~Guard2() { if (p) mh_audio_data_free(p); } } g2{nullptr};

        if ((int) ad->sample_rate != doc.sample_rate)
        {
            if (!in.resample)
                throwErr("input " + in.id + ": file sample rate "
                         + juce::String((int) ad->sample_rate)
                         + " does not match project sample_rate "
                         + juce::String(doc.sample_rate)
                         + " (enable resample on the input to convert)");
            char rerr[256] = {0};
            MH_AudioData* rs = mh_audio_resample_ex(
                ad->data, ad->channels, (unsigned int) ad->frames,
                ad->sample_rate, (unsigned int) doc.sample_rate,
                (MH_ResampleQuality) resampleQualityFromName(in.resample_quality),
                rerr, sizeof(rerr));
            if (!rs)
                throwErr("input " + in.id + ": resample "
                         + juce::String((int) ad->sample_rate) + " -> "
                         + juce::String(doc.sample_rate) + " failed: "
                         + juce::String(static_cast<const char*>(rerr)));
            g2.p = rs;
            use  = rs;
        }

        if ((int) use->channels != in.channels)
            throwErr("input " + in.id + ": file has "
                     + juce::String((int) use->channels)
                     + " channels, project declares "
                     + juce::String(in.channels));

        std::vector<float> planar;
        deinterleave(use->data, in.channels, (int) use->frames, planar);
        loaded->input_audio.push_back(std::move(planar));
        loaded->input_frames.push_back((int) use->frames);
    }

    // Compute render length. Only meaningful for file rendering;
    // live playback runs until the user stops it and ignores
    // duration_frames. If we can't derive a length (no file inputs
    // and no explicit duration_seconds), leave it at 0 -- live mode
    // will work fine and renderProject enforces its own non-zero
    // requirement before writing files.
    if (doc.duration_seconds.has_value())
    {
        loaded->duration_frames = (int) std::lround(
            *doc.duration_seconds * (double) doc.sample_rate);
    }
    else if (!loaded->input_frames.empty())
    {
        int maxF = 0;
        for (int f : loaded->input_frames) maxF = std::max(maxF, f);
        loaded->duration_frames = maxF;
    }
    else
    {
        loaded->duration_frames = 0;
    }

    // Open plugins. Prefer the descriptor (AudioUnits, which have no file
    // path) via mh_open_desc; fall back to the path via mh_open.
    for (auto& pl : doc.plugins)
    {
        char err[512] = {0};
        MH_Plugin* p = nullptr;
        if (pl.descriptor.isNotEmpty())
        {
            juce::MemoryBlock db;
            if (!decodeBase64(pl.descriptor, db))
                throwErr("plugin " + pl.id + ": malformed descriptor");
            const juce::String pd_xml = juce::String::fromUTF8(
                static_cast<const char*>(db.getData()), (int) db.getSize());
            p = mh_open_desc(pd_xml.toRawUTF8(),
                             (double) doc.sample_rate, doc.block_size,
                             /*req_in=*/0, /*req_out=*/0, err, sizeof(err));
        }
        else
        {
            if (!pl.path.exists())
                throwErr("plugin path not found: " + pl.path.getFullPathName());
            p = mh_open(pl.path.getFullPathName().toRawUTF8(),
                        (double) doc.sample_rate, doc.block_size,
                        /*req_in=*/0, /*req_out=*/0, err, sizeof(err));
        }
        if (!p)
            throwErr("plugin " + pl.id + " failed to open: "
                     + juce::String(static_cast<const char*>(err)));
        loaded->plugins.push_back(p);

        if (pl.state_b64.isNotEmpty())
        {
            juce::MemoryBlock mb;
            if (!decodeBase64(pl.state_b64, mb))
                throwErr("plugin " + pl.id + ": malformed state_b64");
            // As in Python: rendering with defaults instead would be silent.
            if (!mh_set_state(p, mb.getData(), (int) mb.getSize()))
                throwErr("plugin " + pl.id + ": state rejected");
        }
    }

    // Build the graph.
    loaded->graph = std::make_unique<minihost::PluginGraph>(
        doc.block_size, (double) doc.sample_rate);
    auto& g = *loaded->graph;

    std::unordered_map<std::string, minihost::PluginGraph::NodeId> id_to_node;
    // Single dispatch: walk every kind in canonical registry order
    // and let the entry's load_one translate its specs into graph
    // nodes (and record any side effects on LoadedProject). The
    // registry order is what defines input_buffers / output_buffers
    // ordering for the resulting graph -- see node_registry.cpp.
    for (const auto& entry : nodeRegistry())
    {
        const int c = entry.count(doc);
        for (int i = 0; i < c; ++i)
            entry.load_one(doc, i, g, id_to_node, *loaded);
    }
    for (const auto& [id, node] : id_to_node) loaded->node_ids[id] = node;

    // Room for every file message at once plus plugin output, so a block
    // never runs out short of a file that is all SysEx at one instant.
    {
        size_t messages = 256, bytes = 64 * 1024;
        for (const auto& fmi : loaded->file_midi_inputs)
            for (const auto& m : fmi.sysex) { ++messages; bytes += m.size(); }
        loaded->sysex_pool = mh_sysex_pool_create(
            (int) std::min<size_t>(messages, MH_SYSEX_MAX_MESSAGES),
            (int) std::min<size_t>(bytes, 64u * 1024 * 1024));
        if (loaded->sysex_pool == nullptr)
            throwErr("out of memory for the SysEx pool");
        mh_graph_set_sysex_pool(g.handle(), loaded->sysex_pool);
    }

    for (const auto& e : doc.edges)
    {
        auto src_it = id_to_node.find(e.src.toStdString());
        auto dst_it = id_to_node.find(e.dst.toStdString());
        if (src_it == id_to_node.end())
            throwErr("edge references unknown src id: " + e.src);
        if (dst_it == id_to_node.end())
            throwErr("edge references unknown dst id: " + e.dst);
        if (e.kind == EdgeKind::Midi)
            // dst_port is reused for MIDI edges so that merges with
            // multiple inputs can be addressed. Single-port consumers
            // accept only dst_port == 0; the graph compiler enforces
            // this at compile time.
            g.connectMidiPort(src_it->second, dst_it->second,
                              e.dst_port);
        else
            g.connect(src_it->second, dst_it->second, e.dst_port);
    }

    // Legacy migration: pre-MIDI-routing projects expressed live MIDI
    // fan-out via PluginNodeSpec::receives_midi. If the loaded document
    // has no midi_inputs but at least one plugin opts in, synthesize a
    // MIDI_INPUT node and connect it to those plugins so live MIDI
    // continues to drive them through the new routing path. The
    // ProjectDocument is left unchanged on disk; the migration only
    // affects the in-memory graph.
    //
    // Only wire plugins that actually accept MIDI. receives_midi defaults
    // to true, so an effect-only graph would otherwise try to connect MIDI
    // to a plugin the graph compiler rejects (connectMidi throws), aborting
    // the whole load. The opened instance is authoritative -- the cached
    // accepts_midi flag on the spec may be stale or absent for plugins
    // loaded from disk without a fresh probe.
    //
    // A plugin that already has an incoming MIDI edge (from a sequencer,
    // clock or MIDI processor) is routed, not legacy: a second MIDI source
    // on its port would displace the routed one.
    if (doc.midi_inputs.empty())
    {
        std::vector<MH_NodeId> recv_nodes;
        for (size_t i = 0; i < doc.plugins.size(); ++i)
        {
            const auto& pl = doc.plugins[i];
            if (!pl.receives_midi) continue;
            const bool routed = std::any_of(doc.edges.begin(), doc.edges.end(),
                [&pl](const EdgeSpec& e) {
                    return e.kind == EdgeKind::Midi && e.dst == pl.id; });
            if (routed) continue;
            MH_Info info{};
            if (mh_get_info(loaded->plugins[i], &info) && info.accepts_midi)
                recv_nodes.push_back(id_to_node[pl.id.toStdString()]);
        }
        if (!recv_nodes.empty())
        {
            auto mi_node = g.addMidiInput();
            loaded->midi_input_node_ids.push_back(mi_node);
            for (auto n : recv_nodes)
                g.connectMidi(mi_node, n);
        }
    }

    g.compile();

    // Automation: resolve each lane's parameter and expand its points.
    for (size_t i = 0; i < doc.automation.size(); ++i)
    {
        const auto& lane = doc.automation[i];
        const auto where = "automation[" + juce::String((int) i) + "] (" + lane.node + "): ";
        size_t k = 0;
        while (k < doc.plugins.size() && doc.plugins[k].id != lane.node) ++k;
        MH_Plugin* p = loaded->plugins[k];
        const int count = mh_get_num_params(p);
        int param = -1;
        if (lane.param.isString())
        {
            // Case-insensitive, first match: as the Python Plugin.find_param.
            const auto want = lane.param.toString().toStdString();
            auto lower = [](std::string s) {
                for (auto& c : s) c = (char) std::tolower((unsigned char) c);
                return s;
            };
            for (int j = 0; j < count && param < 0; ++j)
            {
                MH_ParamInfo info{};
                if (mh_get_param_info(p, j, &info) && lower(info.name) == lower(want))
                    param = j;
            }
            if (param < 0)
                throwErr(where + "no parameter named '" + lane.param.toString() + "'");
        }
        else
        {
            param = (int) lane.param;
            if (param >= count)
                throwErr(where + "param index " + juce::String(param)
                         + " out of range (plugin has " + juce::String(count) + ")");
        }
        const auto node = id_to_node[lane.node.toStdString()];
        auto it = std::find_if(loaded->automation.begin(), loaded->automation.end(),
                               [&](const auto& a) { return a.node == node; });
        if (it == loaded->automation.end())
        {
            loaded->automation.push_back({});
            it = std::prev(loaded->automation.end());
            it->node = node;
        }
        LoadedProject::AutomatedNode::Lane l;
        l.param = param;
        for (const auto& [s, v] : expandAutomation(lane.points, (double) doc.sample_rate))
        {
            l.samples.push_back(s);
            l.values.push_back((float) v);
        }
        it->lanes.push_back(std::move(l));
    }
    for (auto& a : loaded->automation)
    {
        size_t points = 0;
        for (const auto& lane : doc.automation) points += lane.points.size();
        a.scratch.reserve(a.lanes.size()
                              * (size_t) (doc.block_size / kAutomationStep + 8)
                          + points);
    }
    return loaded;
}

juce::String encodePluginState(MH_Plugin* p)
{
    const int size = mh_get_state_size(p);
    if (size <= 0) return {};
    std::vector<unsigned char> buf((size_t) size);
    if (!mh_get_state(p, buf.data(), size)) return {};  // returns 1, not a length
    juce::MemoryOutputStream encoded;
    juce::Base64::convertToBase64(encoded, buf.data(), buf.size());
    return encoded.toString();
}

bool captureLiveState(const LoadedProject& loaded, ProjectDocument& doc)
{
    bool changed = false;
    const size_t n = std::min(loaded.doc.plugins.size(), loaded.plugins.size());
    for (size_t i = 0; i < n; ++i)
    {
        MH_Plugin* p = loaded.plugins[i];
        if (p == nullptr) continue;
        const auto& id = loaded.doc.plugins[i].id;
        auto it = std::find_if(doc.plugins.begin(), doc.plugins.end(),
                               [&id](const PluginNodeSpec& s) { return s.id == id; });
        if (it == doc.plugins.end()) continue;

        const juce::String b64 = encodePluginState(p);
        if (b64.isEmpty()) continue;
        if (b64 == it->state_b64) continue;
        it->state_b64 = b64;
        changed = true;
    }
    return changed;
}

bool fillMissingProbes(ProjectDocument& doc, const LoadedProject& loaded)
{
    bool changed = false;
    const size_t n = std::min(doc.plugins.size(), loaded.plugins.size());
    for (size_t i = 0; i < n; ++i)
    {
        auto& spec = doc.plugins[i];
        if (spec.id != loaded.doc.plugins[i].id || loaded.plugins[i] == nullptr)
            continue;
        if (spec.probed_latency < 0)
        {
            spec.probed_latency = std::max(0, mh_get_latency_samples(loaded.plugins[i]));
            changed = true;
        }
        if (spec.probed_in_channels >= 0)
            continue;
        MH_Info info{};
        if (loaded.plugins[i] == nullptr || !mh_get_info(loaded.plugins[i], &info))
            continue;
        spec.probed_in_channels  = info.num_input_ch;
        spec.probed_out_channels = info.num_output_ch;
        spec.accepts_midi        = info.accepts_midi != 0;
        spec.produces_midi       = info.produces_midi != 0;
        changed = true;
    }
    return changed;
}

bool renderProject(LoadedProject& proj,
                   std::atomic<bool>& cancel_flag,
                   std::function<void(int, int)> progress_callback,
                   juce::String& error,
                   const RenderOptions& options)
{
    const auto& doc = proj.doc;
    if (doc.outputs.empty())
    {
        error = "project has no file 'output' nodes -- file rendering "
                "needs at least one OutputNodeSpec (a device_output "
                "alone is for live playback, not file writing)";
        return false;
    }
    if (proj.duration_frames <= 0)
    {
        error = "cannot determine render length -- the project needs "
                "either an `input` node (length derived from the file) "
                "or an explicit `duration_seconds` field at the top level";
        return false;
    }
    const int block = doc.block_size;
    const int total = proj.duration_frames
        + (int) std::lround(std::max(0.0, options.tail_seconds)
                            * (double) doc.sample_rate);

    // Offline bounce: tell every plugin it is not running live. Plugins
    // use this to switch to their higher-quality, non-causal or
    // higher-oversampling paths, and to stop dropping work under load --
    // rendering a file in the realtime path gives a worse result than
    // the same project deserves. Cleared again on the way out so the
    // same LoadedProject can go back to live playback.
    for (auto* plugin : proj.plugins)
        mh_set_non_realtime(plugin, 1);
    struct RealtimeRestore {
        LoadedProject& p;
        ~RealtimeRestore() { for (auto* pl : p.plugins) mh_set_non_realtime(pl, 0); }
    } realtime_restore{proj};

    // Input buffer table covers file-source inputs (staged from
    // decoded WAV/FLAC data per block), device_input nodes (live
    // only; file render keeps them silent), and metronome nodes
    // (live only; same). Ordering matches the loader: file inputs
    // first, then device_inputs, then metronomes.
    const size_t n_file_in  = proj.doc.inputs.size();
    const size_t n_dev_in   = proj.doc.device_inputs.size();
    const size_t n_met_in   = proj.doc.metronomes.size();
    const size_t n_audio_in = n_file_in + n_dev_in + n_met_in;
    std::vector<std::vector<float>>  in_planar(n_audio_in);
    std::vector<std::vector<const float*>> in_ch_ptrs(n_audio_in);
    std::vector<const float* const*> in_top_ptrs(n_audio_in);
    auto in_ch_at = [&](size_t i) -> int {
        if (i < n_file_in) return proj.doc.inputs[i].channels;
        if (i < n_file_in + n_dev_in)
            return proj.doc.device_inputs[i - n_file_in].channels;
        return proj.doc.metronomes[i - n_file_in - n_dev_in].channels;
    };
    for (size_t i = 0; i < n_audio_in; ++i)
    {
        const int ch = in_ch_at(i);
        in_planar[i].assign((size_t) ch * (size_t) block, 0.0f);
        in_ch_ptrs[i].resize((size_t) ch);
        for (int c = 0; c < ch; ++c)
            in_ch_ptrs[i][(size_t) c]
                = in_planar[i].data() + (size_t) c * block;
        in_top_ptrs[i] = in_ch_ptrs[i].data();
    }

    // Output buffer table covers file-sink outputs (written to disk
    // via the accumulator below), device_output nodes (scratch only;
    // samples discarded in file render), and meter nodes (scratch
    // only; live peak capture is skipped during file render). Order
    // matches the loader.
    const size_t n_file_out   = proj.doc.outputs.size();
    const size_t n_dev_out    = proj.doc.device_outputs.size();
    const size_t n_meters_out = proj.doc.meters.size();
    const size_t n_audio_out  = n_file_out + n_dev_out + n_meters_out
                              + proj.doc.scopes.size();
    std::vector<std::vector<float>>  out_planar(n_audio_out);
    std::vector<std::vector<float*>> out_ch_ptrs(n_audio_out);
    std::vector<float* const*>       out_top_ptrs(n_audio_out);
    auto out_ch_at = [&](size_t i) -> int {
        if (i < n_file_out) return proj.doc.outputs[i].channels;
        if (i < n_file_out + n_dev_out)
            return proj.doc.device_outputs[i - n_file_out].channels;
        if (i < n_file_out + n_dev_out + n_meters_out)
            return proj.doc.meters[i - n_file_out - n_dev_out].channels;
        return proj.doc.scopes[i - n_file_out - n_dev_out - n_meters_out].channels;
    };
    for (size_t i = 0; i < n_audio_out; ++i)
    {
        const int ch = out_ch_at(i);
        out_planar[i].assign((size_t) ch * (size_t) block, 0.0f);
        out_ch_ptrs[i].resize((size_t) ch);
        for (int c = 0; c < ch; ++c)
            out_ch_ptrs[i][(size_t) c]
                = out_planar[i].data() + (size_t) c * block;
        out_top_ptrs[i] = out_ch_ptrs[i].data();
    }

    // Per-output accumulator (planar) covering the full render.
    std::vector<std::vector<std::vector<float>>> accum(proj.doc.outputs.size());
    for (size_t i = 0; i < proj.doc.outputs.size(); ++i)
    {
        const int ch = proj.doc.outputs[i].channels;
        accum[i].assign((size_t) ch, std::vector<float>((size_t) total, 0.0f));
    }

    // Per-file-input cursors into each MIDI source's sorted event list, so
    // staging a block is a forward walk rather than a rescan.
    std::vector<size_t> midi_cursors(proj.file_midi_inputs.size(), 0);
    // One buffer per MIDI source: mh_graph_set_midi_input_events borrows
    // the pointer until render_block, so sources must not share one.
    std::vector<std::vector<MH_MidiEvent>> file_midi(proj.file_midi_inputs.size());
    std::vector<std::vector<MH_MidiEvent>> seq_midi(proj.sequencer_node_ids.size());
    std::vector<std::vector<MH_MidiEvent>> step_seq_midi(proj.step_sequencer_node_ids.size());

    int frame = 0;
    while (frame < total)
    {
        if (cancel_flag.load(std::memory_order_relaxed))
        {
            error = "cancelled";
            return false;
        }
        const int n = std::min(block, total - frame);

        // Stage MIDI inputs: events in [frame, frame + n), rebased to a
        // block-local sample offset (mirrors the Python renderer). Must be
        // re-staged every block; the graph clears pending events after each
        // render_block.
        const int block_end = frame + n;
        mh_sysex_pool_clear(proj.sysex_pool);
        for (size_t mi = 0; mi < proj.file_midi_inputs.size(); ++mi)
        {
            auto& fmi = proj.file_midi_inputs[mi];
            size_t& cur = midi_cursors[mi];
            auto& block_midi = file_midi[mi];
            block_midi.clear();
            while (cur < fmi.events.size()
                   && fmi.events[cur].sample_offset < block_end)
            {
                MH_MidiEvent e = fmi.events[cur];
                e.sample_offset -= frame;
                block_midi.push_back(e);
                ++cur;
            }
            proj.stageSysEx(fmi, block_midi.data(), block_midi.data() + block_midi.size());
            block_midi.erase(std::remove_if(block_midi.begin(), block_midi.end(),
                                            [](const MH_MidiEvent& e) { return e.status == 0; }),
                             block_midi.end());
            mh_graph_set_midi_input_events(
                proj.graph->handle(), fmi.node_id,
                block_midi.empty() ? nullptr : block_midi.data(),
                (int) block_midi.size());
        }

        // Sequencers: the same generator LiveEngine runs, at the project
        // tempo. Notes still sounding when the render ends are not released.
        for (size_t q = 0; q < proj.sequencer_node_ids.size(); ++q)
        {
            auto& buf = seq_midi[q];
            buf.clear();
            sequencerEvents(doc.sequencers[q].params, (double) doc.sample_rate,
                            doc.effectiveBpm(), frame, block_end,
                            [&](long long at, MH_MidiEvent e) {
                                e.sample_offset = (int) (at - frame);
                                buf.push_back(e);
                            });
            mh_graph_set_midi_input_events(
                proj.graph->handle(), proj.sequencer_node_ids[q],
                buf.empty() ? nullptr : buf.data(), (int) buf.size());
        }

        for (size_t q = 0; q < proj.step_sequencer_node_ids.size(); ++q)
        {
            const auto& lanes = doc.step_sequencers[q].lanes;
            auto& buf = step_seq_midi[q];
            buf.clear();
            sequencerLanesEvents(lanes.data(), (int) lanes.size(),
                                 (double) doc.sample_rate, doc.effectiveBpm(),
                                 frame, block_end,
                                 [&](long long at, MH_MidiEvent e) {
                                     e.sample_offset = (int) (at - frame);
                                     buf.push_back(e);
                                 });
            mh_graph_set_midi_input_events(
                proj.graph->handle(), proj.step_sequencer_node_ids[q],
                buf.empty() ? nullptr : buf.data(), (int) buf.size());
        }

        proj.stageAutomation(frame, n);

        // Stage inputs.
        for (size_t i = 0; i < proj.doc.inputs.size(); ++i)
        {
            const int ch = proj.doc.inputs[i].channels;
            const int avail = std::max(0, std::min(n, proj.input_frames[i] - frame));
            const float* src_base = proj.input_audio[i].data();
            const int src_frames  = proj.input_frames[i];
            for (int c = 0; c < ch; ++c)
            {
                float* dst = in_planar[i].data() + (size_t) c * block;
                const float* src = src_base + (size_t) c * src_frames + frame;
                if (avail > 0)
                    std::memcpy(dst, src, (size_t) avail * sizeof(float));
                if (avail < n)
                    std::memset(dst + avail, 0,
                                (size_t)(n - avail) * sizeof(float));
            }
        }

        try {
            proj.graph->renderBlock(in_top_ptrs.data(),
                                    (int) n_audio_in,
                                    out_top_ptrs.data(),
                                    (int) n_audio_out,
                                    n);
        } catch (const std::exception& e) {
            error = juce::String("render_block failed: ") + e.what();
            return false;
        }

        if (options.after_block) options.after_block(frame, n);

        // Capture outputs into accumulator.
        for (size_t i = 0; i < proj.doc.outputs.size(); ++i)
        {
            const int ch = proj.doc.outputs[i].channels;
            for (int c = 0; c < ch; ++c)
            {
                const float* src = out_planar[i].data()
                                 + (size_t) c * block;
                std::memcpy(accum[i][(size_t) c].data() + frame,
                            src, (size_t) n * sizeof(float));
            }
        }

        frame += n;
        if (progress_callback) progress_callback(frame, total);
    }

    // Optional normalization: find the peak across all outputs and
    // scale so the peak == 10^(dbfs/20). Silence is left alone.
    if (options.normalize_dbfs != 0.0)
    {
        float peak = 0.0f;
        for (const auto& planar : accum)
            for (const auto& ch : planar)
                for (float s : ch) peak = std::max(peak, std::fabs(s));
        if (peak > 1e-9f)
        {
            const double target = std::pow(10.0, options.normalize_dbfs / 20.0);
            const float  gain   = (float) (target / peak);
            for (auto& planar : accum)
                for (auto& ch : planar)
                    for (float& s : ch) s *= gain;
        }
    }

    // Write sinks.
    for (size_t i = 0; i < proj.doc.outputs.size(); ++i)
    {
        const auto& on = proj.doc.outputs[i];
        on.sink.getParentDirectory().createDirectory();
        std::vector<float> interleaved;
        interleave(accum[i], total, interleaved);
        const int bit_depth = options.bit_depth_override > 0
                            ? options.bit_depth_override
                            : on.bit_depth;
        char err[256] = {0};
        const int ok = mh_audio_write(
            on.sink.getFullPathName().toRawUTF8(),
            interleaved.data(),
            (unsigned) on.channels,
            (unsigned) total,
            (unsigned) doc.sample_rate,
            bit_depth,
            err, sizeof(err));
        if (!ok)
        {
            error = "mh_audio_write failed for "
                  + on.sink.getFullPathName() + ": "
                  + juce::String(static_cast<const char*>(err));
            return false;
        }
    }
    return true;
}

} // namespace minihost_desktop::project
