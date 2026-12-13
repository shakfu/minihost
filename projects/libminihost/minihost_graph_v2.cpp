// minihost_graph_v2.cpp
// General-DAG graph executor. See minihost_graph_v2.h for design.

#include "minihost_graph_v2.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

struct Edge {
    MH_NodeId src_node;
    int       src_port;        // always 0 in v1
    MH_NodeId dst_node;
    int       dst_port;
    int       channels;        // set at connect time
};

struct MidiEdge {
    MH_NodeId src_node;
    MH_NodeId dst_node;
    int       dst_port;   // 0 except for MH_NODE_MIDI_MERGE
};

// Per-plugin midi-out capture buffer (events).
constexpr int kMidiBufCapacity = MH_GRAPH_MIDI_OUTPUT_CAPACITY;

// Longest delay latency compensation applies, in samples (a power of two:
// ring indices wrap with a mask). 0.68 s at 48 kHz.
constexpr int kMaxCompensation = 1 << 15;

struct Node {
    MH_NodeKind kind;

    // For plugin nodes only.
    MH_Plugin*  plugin = nullptr;
    // Host-level bypass: input copied to output, MIDI passed through.
    bool        bypass = false;

    // Channel counts. Output is the node's single output port; input
    // counts are per dst_port for mix nodes (all equal), or a single
    // value for plugin/output. Input nodes have no inputs.
    int         input_channels  = 0;   // per port; mix: same on every port
    int         num_input_ports = 0;
    int         output_channels = 0;

    // Mix-only: per-input gains. size == num_input_ports.
    std::vector<float> mix_gains;

    // Resolved at compile: for each input port, the buffer source.
    // For plugin/output: input_sources.size() == 1.
    // For mix:           input_sources.size() == num_input_ports.
    // Each entry references either the caller's input buffer (for an
    // upstream input node, which has no pool buffer) or a pool entry.
    struct InputRef {
        bool        from_caller;   // true => upstream is an input node
        bool        is_silent;     // true => unwired plugin port; feed silence
        int         caller_index;  // index into input_buffers[]
        int         pool_index;    // index into pool_storage_, when !from_caller
    };
    std::vector<InputRef> input_sources;

    // Delay lines (indices into MH_PluginGraph::delays) that align this
    // node's inputs; run just before the node.
    std::vector<int> input_delays;

    // Resolved at compile: the buffer this node writes to.
    //  - input  : not used at render time (we read straight from caller)
    //  - plugin/mix : index into pool_storage_
    //  - output : caller's output buffer index (caller_index)
    bool out_to_caller   = false;
    int  out_caller_index = 0;
    int  out_pool_index   = -1;

    // For input/output nodes, the position within the graph's
    // input_nodes_ / output_nodes_ list (set at add_input/add_output).
    int io_index = -1;

    // For MH_NODE_PICK_CHANNEL only: which channel of the input to
    // forward to the (single) output channel.
    int pick_channel_index = 0;

    // MIDI capabilities (cached from MH_Info for plugins).
    bool accepts_midi  = false;
    bool produces_midi = false;

    // MIDI routing: at most one incoming MIDI edge per (node, port).
    // For nodes with only a single MIDI input port (the common case:
    // plugin, MIDI_OUTPUT, MIDI_PROCESSOR) midi_srcs has size 1.
    // For MH_NODE_MIDI_MERGE it has size num_midi_input_ports. An
    // entry of -1 means that port is unconnected (compile catches
    // missing connections via per-port validation).
    int                    num_midi_input_ports = 0;
    std::vector<MH_NodeId> midi_srcs;
    bool                   has_outgoing_midi_edge = false;

    // For MH_NODE_MIDI_PROCESSOR only.
    MH_MidiProcessorParamsEx midi_processor_params{};

    // For MH_NODE_DELAY only. A back-edge delay (samples >=
    // max_block_size) reads its ring in the schedule and is written
    // after it. ring: channels * (mask + 1) floats, sized at compile.
    int                delay_samples   = 0;
    bool               delay_back_edge = false;
    std::vector<float> delay_ring;
    int                delay_mask      = 0;
    int                delay_write     = 0;

    // For MH_NODE_SIGNAL only. pos counts frames since compile; state is
    // the noise generator's.
    MH_SignalParams signal{};
    double          signal_amp    = 0.0;
    long long       signal_period = 0;   // samples; 0 = play once
    long long       signal_pos    = 0;
    std::uint32_t   noise_state   = 1;

    // MIDI buffers:
    //  - midi_out_buf: events produced by this node this block
    //    (MIDI_INPUT: written by set_midi_input_events; plugin: filled
    //    by mh_process_midi_io; MIDI_OUTPUT: copy of upstream events,
    //    drained by get_midi_output_events).
    //  - midi_out_count: number of valid events in midi_out_buf.
    //  - midi_dropped: events lost this block at this node or any MIDI
    //    source upstream of it. Summed per path, so a source reached
    //    twice counts twice, as its events would have.
    std::vector<MH_MidiEvent> midi_out_buf;
    int                       midi_out_count = 0;
    int                       midi_dropped   = 0;

    // For MIDI_INPUT only: borrowed pointer / count staged by caller
    // before render_block; cleared after each render_block.
    const MH_MidiEvent* staged_midi_events = nullptr;
    int                 staged_midi_count  = 0;
};

struct EdgeKey {
    MH_NodeId dst_node;
    int       dst_port;
    bool operator==(const EdgeKey& o) const
    { return dst_node == o.dst_node && dst_port == o.dst_port; }
};

} // namespace

struct MH_PluginGraph {
    int    max_block_size = 0;
    double sample_rate    = 0.0;

    std::vector<Node>      nodes;
    std::vector<Edge>      edges;
    std::vector<MidiEdge>  midi_edges;
    std::vector<MH_NodeId> input_nodes_;   // node ids in add order
    std::vector<MH_NodeId> output_nodes_;

    // Filled at compile.
    bool                    compiled = false;
    std::vector<MH_NodeId>  schedule;

    // Single zero-filled buffer sized max_block_size, used to feed
    // silence into plugin nodes whose audio input port is unwired
    // (instruments / synths typically don't need a wired input but
    // their JUCE descriptor still reports one).
    std::vector<float>                silence_buf;

    // Per-pool-entry: channels * max_block_size floats (contiguous).
    // Pointer table for handing planar views to mh_process.
    std::vector<std::vector<float>>   pool_storage;
    std::vector<std::vector<float*>>  pool_ptrs;        // [pool][channel] -> frame_ptr

    // Latency compensation. Each input of a fan-in node goes through a
    // delay line into its own pool entry (index >= nodes.size()).
    struct DelayLine {
        bool               from_caller  = false;
        int                caller_index = -1;
        int                pool_index   = -1;   // source, when !from_caller
        MH_NodeId          src_node     = -1;
        int                out_pool     = -1;   // delayed copy
        int                channels     = 0;
        int                delay        = 0;    // samples, < kMaxCompensation
        int                write        = 0;
        std::vector<float> ring;                // channels * kMaxCompensation
    };
    std::vector<DelayLine> delays;

    // Load metering: nanoseconds spent in each node's processing and
    // frames rendered, since compile. Written by render_block, read by
    // mh_graph_get_node_time on any thread.
    std::unique_ptr<std::atomic<long long>[]> node_ns;
    std::atomic<long long>                    frames_rendered{ 0 };
    std::vector<int>       node_latency;        // per node: output latency in samples

    // Back-edge delay nodes, written after the schedule runs.
    std::vector<MH_NodeId> back_delays;

    // Pending MIDI for the next render_block call, indexed by node id.
    // Caller-owned pointers; cleared after each render_block.
    struct PendingMidi { const MH_MidiEvent* events; int count; };
    std::vector<PendingMidi> pending_midi;  // sized at compile, one per node

    // Pending automation for the next render_block call, indexed by
    // node id. Same lifetime contract as pending_midi.
    struct PendingAuto { const MH_ParamChange* changes; int count; };
    std::vector<PendingAuto> pending_auto;

    // SysEx pool every plugin node uses; see mh_graph_set_sysex_pool.
    std::atomic<MH_SysExPool*> sysex_pool{ nullptr };
};

namespace {

void setErr(char* buf, size_t n, const char* msg)
{
    if (buf == nullptr || n == 0) return;
    std::snprintf(buf, n, "%s", msg);
}

void setErrf(char* buf, size_t n, const char* fmt, ...)
{
    if (buf == nullptr || n == 0) return;
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, n, fmt, args);
    va_end(args);
}

bool inRange(MH_NodeId id, int sz) { return id >= 0 && id < sz; }

// Checks the fields `op` uses; the others may be left zero. An unknown op
// made the processor drop every event.
bool checkProcessorParams(const MH_MidiProcessorParams& p,
                          char* err, size_t n)
{
    // A C caller can store any int in op; reading an out-of-range value
    // through the C++ enum type is undefined, so read the raw integer.
    std::underlying_type<MH_MidiOp>::type op;
    std::memcpy(&op, &p.op, sizeof op);
    switch (op)
    {
    case MH_MIDI_OP_FILTER:
        if (p.min_note < 0 || p.max_note > 127 || p.min_note > p.max_note)
        {
            setErrf(err, n, "filter needs 0 <= min_note <= max_note <= 127, "
                            "got %d..%d", p.min_note, p.max_note);
            return false;
        }
        if (p.channel_mask < 0 || p.channel_mask > 0xFFFF)
        {
            setErrf(err, n, "channel_mask must be in [0, 0xFFFF], got %d",
                    p.channel_mask);
            return false;
        }
        return true;
    case MH_MIDI_OP_TRANSPOSE:
        if (p.transpose_semitones < -127 || p.transpose_semitones > 127)
        {
            setErrf(err, n, "transpose_semitones must be in [-127, 127], got %d",
                    p.transpose_semitones);
            return false;
        }
        return true;
    case MH_MIDI_OP_VELOCITY_CURVE:
        if (!std::isfinite(p.velocity_gamma) || p.velocity_gamma <= 0.0f)
        {
            setErr(err, n, "velocity_gamma must be a finite number > 0");
            return false;
        }
        return true;
    case MH_MIDI_OP_CHANNEL_MAP:
    case MH_MIDI_OP_CC_MAP:
        setErrf(err, n, "op %d needs mh_graph_add_midi_processor_ex", (int) op);
        return false;
    }
    setErr(err, n, "invalid MH_MidiOp");
    return false;
}

bool checkProcessorParamsEx(const MH_MidiProcessorParamsEx& p, char* err, size_t n)
{
    std::underlying_type<MH_MidiOp>::type op;
    std::memcpy(&op, &p.base.op, sizeof op);
    if (op == MH_MIDI_OP_CHANNEL_MAP)
    {
        for (int i = 0; i < 16; ++i)
            if (p.channel_map[i] < -1 || p.channel_map[i] > 15)
            {
                setErrf(err, n, "channel_map[%d] must be -1 or 0..15, got %d",
                        i, p.channel_map[i]);
                return false;
            }
        return true;
    }
    if (op == MH_MIDI_OP_CC_MAP)
    {
        const int v[4] = { p.src_cc, p.dst_cc, p.out_min, p.out_max };
        const char* names[4] = { "src_cc", "dst_cc", "out_min", "out_max" };
        for (int i = 0; i < 4; ++i)
            if (v[i] < 0 || v[i] > 127)
            {
                setErrf(err, n, "%s must be in 0..127, got %d", names[i], v[i]);
                return false;
            }
        return true;
    }
    return checkProcessorParams(p.base, err, n);
}

// The _ex params a plain MH_MidiProcessorParams stands for.
MH_MidiProcessorParamsEx toEx(const MH_MidiProcessorParams& base)
{
    MH_MidiProcessorParamsEx x{};
    x.base = base;
    for (int i = 0; i < 16; ++i) x.channel_map[i] = i;
    x.out_max = 127;
    return x;
}

// Checks the fields `type` uses against the graph's sample rate.
bool checkSignalParams(const MH_SignalParams& p, double sr, char* err, size_t n)
{
    if (!std::isfinite(p.level_db) || p.level_db > 0.0)
    {
        setErr(err, n, "level_db must be a finite number <= 0");
        return false;
    }
    if (!std::isfinite(p.repeat_seconds) || p.repeat_seconds < 0.0)
    {
        setErr(err, n, "repeat_seconds must be a finite number >= 0");
        return false;
    }
    if (p.repeat_seconds > 0.0 && std::llround(p.repeat_seconds * sr) < 1)
    {
        setErr(err, n, "repeat_seconds is shorter than one sample");
        return false;
    }
    const double nyquist = sr / 2.0;
    auto audible = [&](double f, const char* name) {
        if (std::isfinite(f) && f > 0.0 && f <= nyquist) return true;
        setErrf(err, n, "%s must be in (0, %g] Hz, got %g", name, nyquist, f);
        return false;
    };
    // Read the raw integer: an out-of-range value through the enum type
    // is undefined.
    std::underlying_type<MH_SignalType>::type type;
    std::memcpy(&type, &p.type, sizeof type);
    switch (type)
    {
    case MH_SIGNAL_SINE:
        return audible(p.freq, "freq");
    case MH_SIGNAL_SWEEP:
        if (!audible(p.f0, "f0") || !audible(p.f1, "f1")) return false;
        if (p.f0 == p.f1)
        {
            setErr(err, n, "f0 and f1 must differ");
            return false;
        }
        if (!std::isfinite(p.length_seconds) || p.length_seconds <= 0.0)
        {
            setErr(err, n, "length_seconds must be a finite number > 0");
            return false;
        }
        return true;
    case MH_SIGNAL_NOISE:
    case MH_SIGNAL_IMPULSE:
        return true;
    }
    setErr(err, n, "invalid MH_SignalType");
    return false;
}

// A delay stores non-finite and near-denormal samples as 0.
inline float flushSample(float x)
{
    return (std::isfinite(x) && std::fabs(x) >= 1e-30f) ? x : 0.0f;
}

constexpr double kTwoPi = 6.283185307179586476925286766559;

// One sample of a signal node at `local` frames since it (re)started.
double signalSample(Node& n, long long local, double sr)
{
    const auto& p = n.signal;
    switch (p.type)
    {
    case MH_SIGNAL_SINE:
    {
        const double cycles = std::fmod(p.freq * ((double) local / sr), 1.0);
        return std::sin(kTwoPi * cycles);
    }
    case MH_SIGNAL_NOISE:
    {
        if (local == 0) n.noise_state = p.seed != 0 ? p.seed : 1u;
        std::uint32_t x = n.noise_state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        n.noise_state = x;
        return (double) x / 4294967295.0 * 2.0 - 1.0;
    }
    case MH_SIGNAL_SWEEP:
    {
        const double t = (double) local / sr;
        if (t >= p.length_seconds) return 0.0;
        const double L = p.length_seconds / std::log(p.f1 / p.f0);
        return std::sin(kTwoPi * p.f0 * L * (std::exp(t / L) - 1.0));
    }
    case MH_SIGNAL_IMPULSE:
        return local == 0 ? 1.0 : 0.0;
    }
    return 0.0;
}

// Find the edge whose (dst_node, dst_port) matches key. Returns -1
// if none. Linear scan; v1 graphs are small.
int findEdge(const std::vector<Edge>& edges, MH_NodeId dst, int port)
{
    for (size_t i = 0; i < edges.size(); ++i)
        if (edges[i].dst_node == dst && edges[i].dst_port == port)
            return (int) i;
    return -1;
}

} // namespace

namespace {

// Sets every delay line's length from the plugins' current latencies, read
// lock-free. A node's output latency is the latest of its audio inputs
// plus its own (plugins that are not bypassed); each input of a fan-in node
// is delayed by how much earlier it arrives. MIDI is not compensated.
// Audio thread; O(nodes + edges), no allocation.
void updateCompensation(MH_PluginGraph& g)
{
    for (MH_NodeId id : g.schedule)
    {
        const auto& n = g.nodes[(size_t) id];
        // A back-edge delay's input may not have run yet this block, and
        // a delay is intentional, not latency to compensate.
        if (n.kind == MH_NODE_DELAY && n.delay_back_edge)
        {
            g.node_latency[(size_t) id] = 0;
            continue;
        }
        int latest = 0;
        for (int port = 0; port < n.num_input_ports; ++port)
        {
            const int eidx = findEdge(g.edges, id, port);
            if (eidx >= 0)
                latest = std::max(latest, g.node_latency[(size_t) g.edges[(size_t) eidx].src_node]);
        }
        for (int di : n.input_delays)
        {
            auto& dl = g.delays[(size_t) di];
            dl.delay = std::min(latest - g.node_latency[(size_t) dl.src_node],
                                kMaxCompensation - 1);
        }
        const int own = n.kind == MH_NODE_PLUGIN && !n.bypass
                      ? std::max(0, mh_get_latency_samples_rt(n.plugin)) : 0;
        g.node_latency[(size_t) id] = latest + own;
    }
}

} // namespace

extern "C" MH_PluginGraph* mh_graph_create(int max_block_size,
                                          double sample_rate,
                                          char* err_buf, size_t err_buf_size)
{
    if (max_block_size <= 0)
    {
        setErr(err_buf, err_buf_size, "max_block_size must be positive");
        return nullptr;
    }
    if (!(sample_rate > 0.0))
    {
        setErr(err_buf, err_buf_size, "sample_rate must be positive");
        return nullptr;
    }
    auto* g = new MH_PluginGraph();
    g->max_block_size = max_block_size;
    g->sample_rate    = sample_rate;
    return g;
}

extern "C" void mh_graph_close(MH_PluginGraph* g)
{
    if (g == nullptr) return;
    // Plugin nodes are caller-owned.
    delete g;
}

extern "C" MH_NodeId mh_graph_add_plugin(MH_PluginGraph* g, MH_Plugin* p,
                                            char* err_buf, size_t err_buf_size)
{
    if (g == nullptr || p == nullptr)
    {
        setErr(err_buf, err_buf_size, "null graph or plugin");
        return -1;
    }
    if (g->compiled)
    {
        setErr(err_buf, err_buf_size,
               "graph already compiled; add_plugin not permitted");
        return -1;
    }
    // Every node processes each block, so one instance in two nodes would
    // advance its state twice per block.
    for (const auto& other : g->nodes)
    {
        if (other.kind == MH_NODE_PLUGIN && other.plugin == p)
        {
            setErr(err_buf, err_buf_size,
                   "plugin is already a node of this graph");
            return -1;
        }
    }
    MH_Info info{};
    if (!mh_get_info(p, &info))
    {
        setErr(err_buf, err_buf_size, "mh_get_info failed on plugin");
        return -1;
    }
    // The graph documents that every plugin node must have been opened at the
    // graph's sample rate and be able to process its max_block_size, but never
    // checked either. A rate mismatch rendered silently at the wrong rate; a
    // block-size mismatch failed per-block inside mh_process and surfaced as a
    // bare "render_block failed" that named neither the node nor the reason.
    // Both are cheap to catch here, where the offending plugin is still in hand.
    const double rate = mh_get_sample_rate(p);
    if (std::fabs(rate - g->sample_rate) > 0.1)
    {
        setErrf(err_buf, err_buf_size,
                "plugin sample rate %.0f Hz does not match the graph's %.0f Hz; "
                "reopen the plugin at the graph's rate",
                rate, g->sample_rate);
        return -1;
    }
    const int plugin_max_block = mh_get_max_block_size(p);
    if (plugin_max_block < g->max_block_size)
    {
        setErrf(err_buf, err_buf_size,
                "plugin was opened with max_block_size=%d but the graph renders "
                "blocks of up to %d frames; reopen the plugin with "
                "max_block_size >= %d, or create the graph with a smaller "
                "max_block_size",
                plugin_max_block, g->max_block_size, g->max_block_size);
        return -1;
    }
    Node n;
    n.kind            = MH_NODE_PLUGIN;
    n.plugin          = p;
    n.input_channels  = info.num_input_ch;
    // Instruments report num_input_ch == 0 (synths driven by MIDI
    // alone); they don't expose an audio input port and compile
    // doesn't require one to be connected. Effects (num_input_ch > 0)
    // have exactly one audio input port.
    n.num_input_ports = info.num_input_ch > 0 ? 1 : 0;
    n.output_channels = info.num_output_ch;
    n.accepts_midi    = info.accepts_midi != 0;
    n.produces_midi   = info.produces_midi != 0;
    n.input_sources.resize((size_t) n.num_input_ports);
    if (n.accepts_midi)
    {
        n.num_midi_input_ports = 1;
        n.midi_srcs.assign(1, -1);
    }
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" MH_NodeId mh_graph_add_pick_channel(MH_PluginGraph* g,
                                                  int in_channels,
                                                  int channel_index,
                                                  char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (in_channels <= 0)
    {
        setErr(err_buf, err_buf_size,
               "pick_channel in_channels must be positive");
        return -1;
    }
    if (channel_index < 0 || channel_index >= in_channels)
    {
        setErrf(err_buf, err_buf_size,
                "pick_channel channel_index %d out of range [0, %d)",
                channel_index, in_channels);
        return -1;
    }
    Node n;
    n.kind               = MH_NODE_PICK_CHANNEL;
    n.input_channels     = in_channels;
    n.num_input_ports    = 1;
    n.output_channels    = 1;
    n.pick_channel_index = channel_index;
    n.input_sources.resize(1);
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" MH_NodeId mh_graph_add_merge_channels(MH_PluginGraph* g,
                                                    int out_channels,
                                                    char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (out_channels <= 0)
    {
        setErr(err_buf, err_buf_size,
               "merge_channels out_channels must be positive");
        return -1;
    }
    Node n;
    n.kind            = MH_NODE_MERGE_CHANNELS;
    // Each input port is a single channel; we have one port per
    // output channel.
    n.input_channels  = 1;
    n.num_input_ports = out_channels;
    n.output_channels = out_channels;
    n.input_sources.resize((size_t) out_channels);
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" MH_NodeId mh_graph_add_midi_input(MH_PluginGraph* g,
                                                char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    Node n;
    n.kind            = MH_NODE_MIDI_INPUT;
    n.input_channels  = 0;
    n.num_input_ports = 0;
    n.output_channels = 0;
    n.produces_midi   = true;
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" MH_NodeId mh_graph_add_midi_output(MH_PluginGraph* g,
                                                 char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    Node n;
    n.kind                = MH_NODE_MIDI_OUTPUT;
    n.input_channels      = 0;
    n.num_input_ports     = 0;
    n.output_channels     = 0;
    n.accepts_midi        = true;
    n.num_midi_input_ports = 1;
    n.midi_srcs.assign(1, -1);
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" MH_NodeId mh_graph_add_input(MH_PluginGraph* g, int channels,
                                           char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (channels <= 0)
    {
        setErr(err_buf, err_buf_size, "input channels must be positive");
        return -1;
    }
    Node n;
    n.kind            = MH_NODE_INPUT;
    n.input_channels  = 0;
    n.num_input_ports = 0;
    n.output_channels = channels;
    n.io_index        = (int) g->input_nodes_.size();
    g->nodes.push_back(std::move(n));
    MH_NodeId id = (MH_NodeId)(g->nodes.size() - 1);
    g->input_nodes_.push_back(id);
    return id;
}

extern "C" MH_NodeId mh_graph_add_output(MH_PluginGraph* g, int channels,
                                            char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (channels <= 0)
    {
        setErr(err_buf, err_buf_size, "output channels must be positive");
        return -1;
    }
    Node n;
    n.kind            = MH_NODE_OUTPUT;
    n.input_channels  = channels;
    n.num_input_ports = 1;
    n.output_channels = 0;
    n.io_index        = (int) g->output_nodes_.size();
    n.input_sources.resize(1);
    g->nodes.push_back(std::move(n));
    MH_NodeId id = (MH_NodeId)(g->nodes.size() - 1);
    g->output_nodes_.push_back(id);
    return id;
}

extern "C" MH_NodeId mh_graph_add_mix(MH_PluginGraph* g,
                                         int num_inputs, int channels,
                                         char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (num_inputs < 0 || channels <= 0)
    {
        setErr(err_buf, err_buf_size,
               "mix num_inputs must be >= 0 and channels positive");
        return -1;
    }
    Node n;
    n.kind            = MH_NODE_MIX;
    n.input_channels  = channels;
    n.num_input_ports = num_inputs;
    n.output_channels = channels;
    n.mix_gains.assign((size_t) num_inputs, 1.0f);
    n.input_sources.resize((size_t) num_inputs);
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" MH_NodeId mh_graph_add_delay(MH_PluginGraph* g, int channels,
                                        int samples,
                                        char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (channels <= 0)
    {
        setErr(err_buf, err_buf_size, "delay channels must be positive");
        return -1;
    }
    if (samples < 0 || samples > MH_GRAPH_MAX_DELAY_SAMPLES)
    {
        setErrf(err_buf, err_buf_size, "delay samples must be in [0, %d], got %d",
                MH_GRAPH_MAX_DELAY_SAMPLES, samples);
        return -1;
    }
    Node n;
    n.kind            = MH_NODE_DELAY;
    n.input_channels  = channels;
    n.num_input_ports = 1;
    n.output_channels = channels;
    n.input_sources.resize(1);
    n.delay_samples   = samples;
    n.delay_back_edge = samples >= g->max_block_size;
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" MH_NodeId mh_graph_add_signal(MH_PluginGraph* g, int channels,
                                         const MH_SignalParams* params,
                                         char* err_buf, size_t err_buf_size)
{
    if (g == nullptr || params == nullptr)
    {
        setErr(err_buf, err_buf_size, "null graph or params");
        return -1;
    }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (channels <= 0)
    {
        setErr(err_buf, err_buf_size, "signal channels must be positive");
        return -1;
    }
    if (!checkSignalParams(*params, g->sample_rate, err_buf, err_buf_size))
        return -1;
    Node n;
    n.kind            = MH_NODE_SIGNAL;
    n.num_input_ports = 0;
    n.output_channels = channels;
    n.signal          = *params;
    n.signal_amp      = std::pow(10.0, params->level_db / 20.0);
    n.signal_period   = params->repeat_seconds > 0.0
        ? std::llround(params->repeat_seconds * g->sample_rate) : 0;
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" MH_NodeId mh_graph_add_midi_processor(
    MH_PluginGraph* g, MH_MidiProcessorParams params,
    char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (!checkProcessorParams(params, err_buf, err_buf_size)) return -1;
    const auto x = toEx(params);
    return mh_graph_add_midi_processor_ex(g, &x, err_buf, err_buf_size);
}

extern "C" MH_NodeId mh_graph_add_midi_processor_ex(
    MH_PluginGraph* g, const MH_MidiProcessorParamsEx* params,
    char* err_buf, size_t err_buf_size)
{
    if (g == nullptr || params == nullptr)
    {
        setErr(err_buf, err_buf_size, "null graph or params");
        return -1;
    }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (!checkProcessorParamsEx(*params, err_buf, err_buf_size)) return -1;
    Node n;
    n.kind                  = MH_NODE_MIDI_PROCESSOR;
    n.accepts_midi          = true;
    n.produces_midi         = true;
    n.num_midi_input_ports  = 1;
    n.midi_srcs.assign(1, -1);
    n.midi_processor_params = *params;
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" int mh_graph_set_midi_processor_params(
    MH_PluginGraph* g, MH_NodeId node, MH_MidiProcessorParams params)
{
    if (g == nullptr) return 0;
    if (!inRange(node, (int) g->nodes.size())) return 0;
    auto& n = g->nodes[(size_t) node];
    if (n.kind != MH_NODE_MIDI_PROCESSOR) return 0;
    if (!checkProcessorParams(params, nullptr, 0)) return 0;
    n.midi_processor_params = toEx(params);
    return 1;
}

extern "C" int mh_graph_set_midi_processor_params_ex(
    MH_PluginGraph* g, MH_NodeId node, const MH_MidiProcessorParamsEx* params)
{
    if (g == nullptr || params == nullptr) return 0;
    if (!inRange(node, (int) g->nodes.size())) return 0;
    auto& n = g->nodes[(size_t) node];
    if (n.kind != MH_NODE_MIDI_PROCESSOR) return 0;
    if (!checkProcessorParamsEx(*params, nullptr, 0)) return 0;
    n.midi_processor_params = *params;
    return 1;
}

extern "C" MH_NodeId mh_graph_add_midi_merge(
    MH_PluginGraph* g, int num_inputs,
    char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return -1; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return -1; }
    if (num_inputs < 0)
    {
        setErr(err_buf, err_buf_size,
               "midi_merge num_inputs must be >= 0");
        return -1;
    }
    Node n;
    n.kind                 = MH_NODE_MIDI_MERGE;
    n.accepts_midi         = true;
    n.produces_midi        = true;
    n.num_midi_input_ports = num_inputs;
    n.midi_srcs.assign((size_t) num_inputs, -1);
    g->nodes.push_back(std::move(n));
    return (MH_NodeId)(g->nodes.size() - 1);
}

extern "C" int mh_graph_connect(MH_PluginGraph* g,
                                   MH_NodeId src, int src_port,
                                   MH_NodeId dst, int dst_port,
                                   char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return 0; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return 0; }
    const int N = (int) g->nodes.size();
    if (!inRange(src, N) || !inRange(dst, N))
    {
        setErr(err_buf, err_buf_size, "node id out of range");
        return 0;
    }
    if (src_port != 0)
    {
        setErr(err_buf, err_buf_size,
               "src_port must be 0 (only one output port in v1)");
        return 0;
    }
    if (src == dst)
    {
        setErr(err_buf, err_buf_size, "self-edges not allowed");
        return 0;
    }
    auto& dn = g->nodes[(size_t) dst];
    auto& sn = g->nodes[(size_t) src];
    if (dn.kind == MH_NODE_INPUT)
    {
        setErr(err_buf, err_buf_size,
               "cannot connect into an input node");
        return 0;
    }
    if (dn.kind == MH_NODE_SIGNAL)
    {
        setErr(err_buf, err_buf_size,
               "cannot connect into a signal node");
        return 0;
    }
    auto is_midi_kind = [](MH_NodeKind k) {
        return k == MH_NODE_MIDI_INPUT
            || k == MH_NODE_MIDI_OUTPUT
            || k == MH_NODE_MIDI_PROCESSOR
            || k == MH_NODE_MIDI_MERGE;
    };
    if (is_midi_kind(sn.kind) || is_midi_kind(dn.kind))
    {
        setErr(err_buf, err_buf_size,
               "MIDI nodes cannot participate in audio edges; "
               "use mh_graph_connect_midi");
        return 0;
    }
    if (dst_port < 0 || dst_port >= dn.num_input_ports)
    {
        setErrf(err_buf, err_buf_size,
                "dst_port %d out of range [0, %d)", dst_port,
                dn.num_input_ports);
        return 0;
    }
    if (dn.input_channels != sn.output_channels)
    {
        setErrf(err_buf, err_buf_size,
                "channel mismatch on edge: src %d ch, dst %d ch",
                sn.output_channels, dn.input_channels);
        return 0;
    }

    // Overwrite any existing edge to (dst, dst_port).
    int existing = findEdge(g->edges, dst, dst_port);
    Edge e{ src, src_port, dst, dst_port, sn.output_channels };
    if (existing >= 0) g->edges[(size_t) existing] = e;
    else               g->edges.push_back(e);
    return 1;
}

extern "C" int mh_graph_set_node_bypass(MH_PluginGraph* g, MH_NodeId node, int bypass)
{
    if (g == nullptr || g->compiled) return 0;
    if (!inRange(node, (int) g->nodes.size())) return 0;
    auto& n = g->nodes[(size_t) node];
    if (n.kind != MH_NODE_PLUGIN) return 0;
    n.bypass = bypass != 0;
    return 1;
}

extern "C" int mh_graph_set_mix_gain(MH_PluginGraph* g, MH_NodeId mix_node,
                                        int input_index, float gain)
{
    if (g == nullptr) return 0;
    if (!inRange(mix_node, (int) g->nodes.size())) return 0;
    auto& n = g->nodes[(size_t) mix_node];
    if (n.kind != MH_NODE_MIX) return 0;
    if (input_index < 0 || input_index >= (int) n.mix_gains.size()) return 0;
    n.mix_gains[(size_t) input_index] = gain;
    return 1;
}

extern "C" int mh_graph_connect_midi_port(MH_PluginGraph* g,
                                             MH_NodeId src, MH_NodeId dst,
                                             int dst_port,
                                             char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return 0; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "graph already compiled"); return 0; }
    const int N = (int) g->nodes.size();
    if (!inRange(src, N) || !inRange(dst, N))
    {
        setErr(err_buf, err_buf_size, "node id out of range");
        return 0;
    }
    if (src == dst)
    {
        setErr(err_buf, err_buf_size, "self-edges not allowed");
        return 0;
    }
    auto& sn = g->nodes[(size_t) src];
    auto& dn = g->nodes[(size_t) dst];

    // Validate src can produce MIDI.
    bool src_ok = false;
    if (sn.kind == MH_NODE_MIDI_INPUT
        || sn.kind == MH_NODE_MIDI_PROCESSOR
        || sn.kind == MH_NODE_MIDI_MERGE) src_ok = true;
    else if (sn.kind == MH_NODE_PLUGIN && sn.produces_midi) src_ok = true;
    if (!src_ok)
    {
        setErr(err_buf, err_buf_size,
               "src does not produce MIDI (must be MIDI_INPUT, "
               "MIDI_PROCESSOR, MIDI_MERGE, or plugin with "
               "produces_midi=1)");
        return 0;
    }

    // Validate dst can accept MIDI.
    bool dst_ok = false;
    if (dn.kind == MH_NODE_MIDI_OUTPUT
        || dn.kind == MH_NODE_MIDI_PROCESSOR
        || dn.kind == MH_NODE_MIDI_MERGE) dst_ok = true;
    else if (dn.kind == MH_NODE_PLUGIN && dn.accepts_midi) dst_ok = true;
    if (!dst_ok)
    {
        setErr(err_buf, err_buf_size,
               "dst does not accept MIDI (must be MIDI_OUTPUT, "
               "MIDI_PROCESSOR, MIDI_MERGE, or plugin with "
               "accepts_midi=1)");
        return 0;
    }

    if (dst_port < 0 || dst_port >= dn.num_midi_input_ports)
    {
        setErrf(err_buf, err_buf_size,
                "dst_port %d out of range [0, %d) for this dst kind",
                dst_port, dn.num_midi_input_ports);
        return 0;
    }

    // One MIDI edge per (dst, dst_port). Overwrite if one already
    // exists.
    int existing = -1;
    for (size_t i = 0; i < g->midi_edges.size(); ++i)
        if (g->midi_edges[i].dst_node == dst
            && g->midi_edges[i].dst_port == dst_port) { existing = (int) i; break; }
    MidiEdge e{ src, dst, dst_port };
    if (existing >= 0) g->midi_edges[(size_t) existing] = e;
    else               g->midi_edges.push_back(e);
    return 1;
}

extern "C" int mh_graph_connect_midi(MH_PluginGraph* g,
                                        MH_NodeId src, MH_NodeId dst,
                                        char* err_buf, size_t err_buf_size)
{
    return mh_graph_connect_midi_port(g, src, dst, 0, err_buf, err_buf_size);
}

extern "C" int mh_graph_compile(MH_PluginGraph* g,
                                   char* err_buf, size_t err_buf_size)
{
    if (g == nullptr) { setErr(err_buf, err_buf_size, "null graph"); return 0; }
    if (g->compiled)  { setErr(err_buf, err_buf_size,
                               "already compiled"); return 0; }
    if (g->output_nodes_.empty())
    {
        setErr(err_buf, err_buf_size, "graph has no output nodes");
        return 0;
    }

    const int N = (int) g->nodes.size();

    // 1. Validate every required input port is connected.
    //    Mix / output: every port required.
    //    Plugin: input ports tolerate being unwired and are fed
    //    silence at render time. Instruments often expose a stereo
    //    audio input bus (JUCE convention) even though they're
    //    MIDI-driven; requiring users to wire silence in by hand
    //    is hostile UX.
    for (int i = 0; i < N; ++i)
    {
        const auto& n = g->nodes[(size_t) i];
        if (n.kind == MH_NODE_PLUGIN) continue;
        for (int port = 0; port < n.num_input_ports; ++port)
        {
            if (findEdge(g->edges, i, port) < 0)
            {
                setErrf(err_buf, err_buf_size,
                        "node %d input port %d is unconnected",
                        i, port);
                return 0;
            }
        }
        // MIDI sinks must have their required input ports connected.
        // MIDI_OUTPUT and MIDI_PROCESSOR: port 0 required.
        // MIDI_MERGE: every port 0..num_midi_input_ports-1 required.
        // Plugins with accepts_midi: optional (legacy
        // set_node_midi staging covers them when unconnected).
        if (n.kind == MH_NODE_MIDI_OUTPUT
            || n.kind == MH_NODE_MIDI_PROCESSOR
            || n.kind == MH_NODE_MIDI_MERGE)
        {
            for (int p = 0; p < n.num_midi_input_ports; ++p)
            {
                bool found = false;
                for (const auto& me : g->midi_edges)
                    if (me.dst_node == i && me.dst_port == p)
                    { found = true; break; }
                if (!found)
                {
                    setErrf(err_buf, err_buf_size,
                            "node %d MIDI input port %d has no incoming MIDI edge",
                            i, p);
                    return 0;
                }
            }
        }
    }

    // 2. Kahn topological sort. Indegree counts both audio and MIDI
    //    incoming edges so MIDI dependencies are respected. An edge into
    //    a back-edge delay does not order the schedule: the delay reads
    //    only samples written in earlier blocks.
    std::vector<int> indegree((size_t) N, 0);
    std::vector<std::vector<MH_NodeId>> succ((size_t) N);
    for (const auto& e : g->edges)
    {
        if (g->nodes[(size_t) e.dst_node].delay_back_edge) continue;
        indegree[(size_t) e.dst_node]++;
        succ[(size_t) e.src_node].push_back(e.dst_node);
    }
    for (const auto& me : g->midi_edges)
    {
        indegree[(size_t) me.dst_node]++;
        succ[(size_t) me.src_node].push_back(me.dst_node);
    }
    std::vector<MH_NodeId> order;
    order.reserve((size_t) N);
    std::vector<MH_NodeId> ready;
    for (int i = 0; i < N; ++i)
        if (indegree[(size_t) i] == 0) ready.push_back(i);
    while (!ready.empty())
    {
        MH_NodeId u = ready.back();
        ready.pop_back();
        order.push_back(u);
        for (auto v : succ[(size_t) u])
            if (--indegree[(size_t) v] == 0) ready.push_back(v);
    }
    if ((int) order.size() != N)
    {
        setErrf(err_buf, err_buf_size,
                "graph contains a cycle; a feedback loop needs a delay of at "
                "least %d samples (max_block_size)", g->max_block_size);
        return 0;
    }

    // 3. Allocate pool buffers for every non-input, non-output node.
    //    Input nodes alias caller buffers; output nodes write into
    //    caller buffers. We index pool entries on the node id directly
    //    for simplicity (some entries unused -- not a hot path).
    g->silence_buf.assign((size_t) g->max_block_size, 0.0f);
    g->pool_storage.assign((size_t) N, {});
    g->pool_ptrs.assign((size_t) N, {});
    for (int i = 0; i < N; ++i)
    {
        const auto& n = g->nodes[(size_t) i];
        if (n.kind == MH_NODE_PLUGIN
            || n.kind == MH_NODE_MIX
            || n.kind == MH_NODE_PICK_CHANNEL
            || n.kind == MH_NODE_MERGE_CHANNELS
            || n.kind == MH_NODE_DELAY
            || n.kind == MH_NODE_SIGNAL)
        {
            const int ch = n.output_channels;
            const int F  = g->max_block_size;
            g->pool_storage[(size_t) i].assign(
                (size_t) ch * (size_t) F, 0.0f);
            g->pool_ptrs[(size_t) i].resize((size_t) ch);
            for (int c = 0; c < ch; ++c)
                g->pool_ptrs[(size_t) i][(size_t) c]
                    = g->pool_storage[(size_t) i].data() + (size_t) c * F;
        }
    }

    // 4. Resolve every node's input_sources + output target.
    for (int i = 0; i < N; ++i)
    {
        auto& n = g->nodes[(size_t) i];
        for (int port = 0; port < n.num_input_ports; ++port)
        {
            int eidx = findEdge(g->edges, i, port);
            Node::InputRef ref{};
            if (eidx < 0)
            {
                // Only plugin ports are allowed to reach this point
                // unwired (step 1 rejected the others); mark them
                // silent so render feeds zeroes.
                ref.is_silent    = true;
                ref.from_caller  = false;
                ref.caller_index = -1;
                ref.pool_index   = -1;
                n.input_sources[(size_t) port] = ref;
                continue;
            }
            const auto& e = g->edges[(size_t) eidx];
            const auto& src = g->nodes[(size_t) e.src_node];
            if (src.kind == MH_NODE_INPUT)
            {
                ref.from_caller  = true;
                ref.caller_index = src.io_index;
                ref.pool_index   = -1;
            }
            else
            {
                ref.from_caller  = false;
                ref.caller_index = -1;
                ref.pool_index   = e.src_node;
            }
            n.input_sources[(size_t) port] = ref;
        }
        if (n.kind == MH_NODE_OUTPUT)
        {
            n.out_to_caller    = true;
            n.out_caller_index = n.io_index;
            n.out_pool_index   = -1;
        }
        else if (n.kind == MH_NODE_PLUGIN
                 || n.kind == MH_NODE_MIX
                 || n.kind == MH_NODE_PICK_CHANNEL
                 || n.kind == MH_NODE_MERGE_CHANNELS
                 || n.kind == MH_NODE_DELAY
                 || n.kind == MH_NODE_SIGNAL)
        {
            n.out_to_caller    = false;
            n.out_caller_index = -1;
            n.out_pool_index   = i;
        }
    }

    // 5. Resolve MIDI routing: per dst node, cache the upstream src.
    //    Mark sources that have any outgoing MIDI edge so we know
    //    whether to allocate a midi_out capture buffer for them.
    for (const auto& me : g->midi_edges)
    {
        auto& dn = g->nodes[(size_t) me.dst_node];
        dn.midi_srcs[(size_t) me.dst_port] = me.src_node;
        g->nodes[(size_t) me.src_node].has_outgoing_midi_edge = true;
    }

    // 6. Allocate per-node MIDI output buffers:
    //    - MIDI_INPUT  : always (caller stages into staged_midi_events;
    //                    midi_out_buf unused, but allocated for safety)
    //    - PLUGIN with produces_midi=1 and has_outgoing_midi_edge=true:
    //                    capture MIDI from mh_process_midi_io
    //    - MIDI_OUTPUT : holds events copied from upstream this block,
    //                    drained by get_midi_output_events.
    for (int i = 0; i < N; ++i)
    {
        auto& n = g->nodes[(size_t) i];
        bool needs_buf = false;
        if (n.kind == MH_NODE_MIDI_OUTPUT) needs_buf = true;
        else if (n.kind == MH_NODE_PLUGIN
                 && n.produces_midi
                 && n.has_outgoing_midi_edge) needs_buf = true;
        else if ((n.kind == MH_NODE_MIDI_PROCESSOR
                  || n.kind == MH_NODE_MIDI_MERGE)
                 && n.has_outgoing_midi_edge) needs_buf = true;
        if (needs_buf)
            n.midi_out_buf.assign((size_t) kMidiBufCapacity, MH_MidiEvent{});
    }

    // 7. Latency compensation. Every input of a node with two or more
    //    wired audio inputs reads through a delay line, whose length
    //    render_block sets each block from the plugins' current latencies
    //    (see updateCompensation). The rings are sized here, so a latency
    //    change needs no allocation; one past kMaxCompensation is clamped.
    g->node_latency.assign((size_t) N, 0);
    g->delays.clear();
    for (int id = 0; id < N; ++id)
    {
        auto& n = g->nodes[(size_t) id];
        n.input_delays.clear();
        int wired = 0;
        for (int port = 0; port < n.num_input_ports; ++port)
            if (findEdge(g->edges, id, port) >= 0) ++wired;
        if (wired < 2) continue;
        for (int port = 0; port < n.num_input_ports; ++port)
        {
            const int eidx = findEdge(g->edges, id, port);
            if (eidx < 0) continue;
            const auto& e = g->edges[(size_t) eidx];
            auto& ref = n.input_sources[(size_t) port];
            MH_PluginGraph::DelayLine dl;
            dl.from_caller  = ref.from_caller;
            dl.caller_index = ref.caller_index;
            dl.pool_index   = ref.pool_index;
            dl.src_node     = e.src_node;
            dl.channels     = e.channels;
            dl.ring.assign((size_t) e.channels * (size_t) kMaxCompensation, 0.0f);
            dl.out_pool     = (int) g->pool_storage.size();
            const int F = g->max_block_size;
            g->pool_storage.emplace_back((size_t) e.channels * (size_t) F, 0.0f);
            g->pool_ptrs.emplace_back((size_t) e.channels);
            for (int c = 0; c < e.channels; ++c)
                g->pool_ptrs.back()[(size_t) c] = g->pool_storage.back().data() + (size_t) c * F;
            ref.from_caller  = false;
            ref.caller_index = -1;
            ref.pool_index   = dl.out_pool;
            n.input_delays.push_back((int) g->delays.size());
            g->delays.push_back(std::move(dl));
        }
    }

    // 8. Delay rings and signal clocks. A ring holds the delay plus one
    //    block, rounded up to a power of two so indices wrap with a mask.
    g->back_delays.clear();
    for (int id = 0; id < N; ++id)
    {
        auto& n = g->nodes[(size_t) id];
        if (n.kind == MH_NODE_DELAY)
        {
            const long long need = (long long) n.delay_samples + g->max_block_size;
            long long len = 1;
            while (len < need) len <<= 1;
            n.delay_mask  = (int) (len - 1);
            n.delay_write = 0;
            n.delay_ring.assign((size_t) n.output_channels * (size_t) len, 0.0f);
            if (n.delay_back_edge) g->back_delays.push_back(id);
        }
        else if (n.kind == MH_NODE_SIGNAL)
        {
            n.signal_pos  = 0;
            n.noise_state = 1;
        }
    }

    g->node_ns = std::make_unique<std::atomic<long long>[]>((size_t) N);
    for (int i = 0; i < N; ++i) g->node_ns[(size_t) i].store(0, std::memory_order_relaxed);
    g->frames_rendered.store(0, std::memory_order_relaxed);

    g->schedule = std::move(order);
    g->pending_midi.assign((size_t) N, MH_PluginGraph::PendingMidi{nullptr, 0});
    g->pending_auto.assign((size_t) N, MH_PluginGraph::PendingAuto{nullptr, 0});
    g->compiled = true;
    return 1;
}

extern "C" int mh_graph_set_node_midi(MH_PluginGraph* g, MH_NodeId node,
                                         const MH_MidiEvent* events,
                                         int num_events)
{
    if (g == nullptr) return 0;
    if (!g->compiled) return 0;
    if (!inRange(node, (int) g->nodes.size())) return 0;
    if (g->nodes[(size_t) node].kind != MH_NODE_PLUGIN) return 0;
    g->pending_midi[(size_t) node].events = events;
    g->pending_midi[(size_t) node].count  = events ? num_events : 0;
    return 1;
}

extern "C" int mh_graph_set_midi_input_events(MH_PluginGraph* g, MH_NodeId node,
                                                 const MH_MidiEvent* events,
                                                 int num_events)
{
    if (g == nullptr) return 0;
    if (!g->compiled) return 0;
    if (!inRange(node, (int) g->nodes.size())) return 0;
    auto& n = g->nodes[(size_t) node];
    if (n.kind != MH_NODE_MIDI_INPUT) return 0;
    n.staged_midi_events = events;
    n.staged_midi_count  = events ? num_events : 0;
    return 1;
}

extern "C" int mh_graph_get_midi_output_events(MH_PluginGraph* g, MH_NodeId node,
                                                  MH_MidiEvent* out_buf,
                                                  int capacity,
                                                  int* num_events_out)
{
    if (g == nullptr) return 0;
    if (!g->compiled) return 0;
    if (!inRange(node, (int) g->nodes.size())) return 0;
    auto& n = g->nodes[(size_t) node];
    if (n.kind != MH_NODE_MIDI_OUTPUT) return 0;
    const int stored = n.midi_out_count;
    if (num_events_out) *num_events_out = stored;
    if (out_buf != nullptr && capacity > 0)
    {
        const int to_copy = stored < capacity ? stored : capacity;
        for (int i = 0; i < to_copy; ++i)
            out_buf[i] = n.midi_out_buf[(size_t) i];
    }
    return 1;
}

extern "C" int mh_graph_set_sysex_pool(MH_PluginGraph* g, MH_SysExPool* pool)
{
    if (g == nullptr) return 0;
    g->sysex_pool.store(pool, std::memory_order_release);
    return 1;
}

extern "C" int mh_graph_get_midi_output_dropped(MH_PluginGraph* g,
                                                   MH_NodeId node,
                                                   int* dropped_out)
{
    if (g == nullptr) return 0;
    if (!g->compiled) return 0;
    if (!inRange(node, (int) g->nodes.size())) return 0;
    const auto& n = g->nodes[(size_t) node];
    if (n.kind != MH_NODE_MIDI_OUTPUT) return 0;
    if (dropped_out) *dropped_out = n.midi_dropped;
    return 1;
}

extern "C" int mh_graph_set_node_automation(MH_PluginGraph* g, MH_NodeId node,
                                               const MH_ParamChange* changes,
                                               int num_changes)
{
    if (g == nullptr) return 0;
    if (!g->compiled) return 0;
    if (!inRange(node, (int) g->nodes.size())) return 0;
    if (g->nodes[(size_t) node].kind != MH_NODE_PLUGIN) return 0;
    g->pending_auto[(size_t) node].changes = changes;
    g->pending_auto[(size_t) node].count
        = changes ? num_changes : 0;
    return 1;
}

extern "C" int mh_graph_render_block(MH_PluginGraph* g,
                                        const float* const* const* input_buffers,
                                        int num_input_nodes,
                                        float* const* const* output_buffers,
                                        int num_output_nodes,
                                        int nframes)
{
    if (g == nullptr || !g->compiled) return 0;
    if (nframes <= 0 || nframes > g->max_block_size) return 0;
    if (num_input_nodes  != (int) g->input_nodes_.size())  return 0;
    if (num_output_nodes != (int) g->output_nodes_.size()) return 0;
    if (num_input_nodes  > 0 && input_buffers  == nullptr) return 0;
    if (num_output_nodes > 0 && output_buffers == nullptr) return 0;

    if (!g->delays.empty()) updateCompensation(*g);

    for (MH_NodeId id : g->schedule)
    {
        Node& n = g->nodes[(size_t) id];

        for (int di : n.input_delays)
        {
            auto& dl = g->delays[(size_t) di];
            for (int c = 0; c < dl.channels; ++c)
            {
                const float* src = dl.from_caller
                    ? input_buffers[(size_t) dl.caller_index][c]
                    : g->pool_ptrs[(size_t) dl.pool_index][(size_t) c];
                float* dst  = g->pool_ptrs[(size_t) dl.out_pool][(size_t) c];
                float* ring = dl.ring.data() + (size_t) c * (size_t) kMaxCompensation;
                int    w    = dl.write;
                for (int i = 0; i < nframes; ++i)
                {
                    ring[w] = src[i];
                    dst[i]  = ring[(w - dl.delay) & (kMaxCompensation - 1)];
                    w = (w + 1) & (kMaxCompensation - 1);
                }
            }
            dl.write = (dl.write + nframes) & (kMaxCompensation - 1);
        }

        switch (n.kind)
        {
        case MH_NODE_INPUT:
            // No work: the buffer lives in the caller; downstream
            // nodes read straight from input_buffers[io_index].
            break;

        case MH_NODE_OUTPUT:
        {
            // Copy from upstream into caller's output buffer.
            const auto& ref = n.input_sources[0];
            float* const* dst = output_buffers[(size_t) n.io_index];
            const int ch = n.input_channels;
            if (ref.from_caller)
            {
                const float* const* src
                    = input_buffers[(size_t) ref.caller_index];
                for (int c = 0; c < ch; ++c)
                    std::memcpy(dst[c], src[c],
                                (size_t) nframes * sizeof(float));
            }
            else
            {
                const auto& src = g->pool_ptrs[(size_t) ref.pool_index];
                for (int c = 0; c < ch; ++c)
                    std::memcpy(dst[c], src[(size_t) c],
                                (size_t) nframes * sizeof(float));
            }
            break;
        }

        case MH_NODE_PLUGIN:
        {
            const int in_ch  = n.input_channels;
            const int out_ch = n.output_channels;

            // Build planar pointer arrays for mh_process. Instruments
            // (in_ch == 0, num_input_ports == 0) have no audio input
            // and skip the input-resolution step entirely; mh_process
            // accepts a null inputs pointer table in that case.
            const float* in_ptrs[64];
            const int kMaxCh = 64;
            if (in_ch > kMaxCh) return 0;
            // Null table, not an uninitialised one: mh_process* documents a
            // null `inputs` as "silence in", and only the plugin reporting
            // zero input channels keeps it from reading these slots.
            const float* const* in_table = nullptr;
            if (n.num_input_ports > 0)
            {
                in_table = in_ptrs;
                const auto& ref = n.input_sources[0];
                if (ref.is_silent)
                {
                    // Unwired: every channel reads from the shared
                    // zero-filled silence buffer.
                    for (int c = 0; c < in_ch; ++c)
                        in_ptrs[c] = g->silence_buf.data();
                }
                else if (ref.from_caller)
                {
                    const float* const* src
                        = input_buffers[(size_t) ref.caller_index];
                    for (int c = 0; c < in_ch; ++c) in_ptrs[c] = src[c];
                }
                else
                {
                    const auto& src = g->pool_ptrs[(size_t) ref.pool_index];
                    for (int c = 0; c < in_ch; ++c)
                        in_ptrs[c] = src[(size_t) c];
                }
            }

            float** out_ptrs_raw = g->pool_ptrs[(size_t) id].data();

            // Resolve MIDI input: incoming MIDI edge (port 0) wins;
            // otherwise fall back to events staged via set_node_midi
            // (legacy).
            const MH_MidiEvent* midi_in_evts = nullptr;
            int                 midi_in_n    = 0;
            const MH_NodeId midi_src0
                = (!n.midi_srcs.empty()) ? n.midi_srcs[0] : -1;
            // Input lost upstream is reported downstream, and so is overflow
            // of the plugin's own output (added after processing).
            n.midi_dropped = 0;
            if (midi_src0 >= 0)
            {
                const Node& s = g->nodes[(size_t) midi_src0];
                n.midi_dropped = s.midi_dropped;
                if (s.kind == MH_NODE_MIDI_INPUT)
                {
                    midi_in_evts = s.staged_midi_events;
                    midi_in_n    = s.staged_midi_count;
                }
                else
                {
                    // Plugin / processor / merge source: events live in
                    // s.midi_out_buf, populated earlier in topo.
                    midi_in_evts = s.midi_out_buf.empty()
                                       ? nullptr : s.midi_out_buf.data();
                    midi_in_n    = s.midi_out_count;
                }
            }
            else
            {
                const auto& pm = g->pending_midi[(size_t) id];
                midi_in_evts = pm.events;
                midi_in_n    = pm.count;
            }

            // Determine if we need to capture this plugin's MIDI
            // output (downstream consumer wired up).
            const bool capture_midi_out
                = n.produces_midi && n.has_outgoing_midi_edge;
            MH_MidiEvent* midi_out_ptr = nullptr;
            int           midi_out_cap = 0;
            int           midi_out_n   = 0;
            if (capture_midi_out)
            {
                midi_out_ptr = n.midi_out_buf.data();
                midi_out_cap = (int) n.midi_out_buf.size();
            }

            if (n.bypass)
            {
                // Matching channels pass through; extra outputs are silent.
                for (int c = 0; c < out_ch; ++c)
                {
                    float* dst = out_ptrs_raw[c];
                    if (in_table != nullptr && c < in_ch)
                        std::memcpy(dst, in_table[c], (size_t) nframes * sizeof(float));
                    else
                        std::memset(dst, 0, (size_t) nframes * sizeof(float));
                }
                if (capture_midi_out)
                {
                    const int keep = std::min(midi_in_n, midi_out_cap);
                    for (int i = 0; i < keep; ++i) midi_out_ptr[i] = midi_in_evts[i];
                    n.midi_out_count = keep;
                    n.midi_dropped  += midi_in_n - keep;
                }
                break;
            }

            const auto& autm = g->pending_auto[(size_t) id];
            MH_SysExPool* pool = g->sysex_pool.load(std::memory_order_acquire);
            const auto t0 = std::chrono::steady_clock::now();
            int r;
            if (autm.count > 0)
                r = mh_process_auto_pool(
                        n.plugin, in_table, out_ptrs_raw, nframes,
                        midi_in_evts, midi_in_n,
                        midi_out_ptr, midi_out_cap,
                        capture_midi_out ? &midi_out_n : nullptr,
                        autm.changes, autm.count, pool);
            else if (capture_midi_out || midi_in_n > 0)
                r = mh_process_midi_io_pool(n.plugin, in_table, out_ptrs_raw,
                                            nframes,
                                            midi_in_evts, midi_in_n,
                                            midi_out_ptr, midi_out_cap,
                                            capture_midi_out ? &midi_out_n : nullptr,
                                            pool);
            else
                r = mh_process(n.plugin, in_table, out_ptrs_raw, nframes);
            g->node_ns[(size_t) id].fetch_add(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count(),
                std::memory_order_relaxed);
            if (!r) return 0;
            if (capture_midi_out)
            {
                // mh_process_midi_io / mh_process_auto write up to
                // capacity; we store the (possibly truncated) count
                // and treat n.midi_out_buf[0..count) as live events.
                n.midi_out_count = midi_out_n;
                n.midi_dropped += mh_get_midi_out_dropped(n.plugin)
                                + mh_get_sysex_dropped(n.plugin);
            }
            break;
        }

        case MH_NODE_MIDI_INPUT:
            // No work at render time. Events live in
            // n.staged_midi_events for downstream consumers.
            break;

        case MH_NODE_MIDI_OUTPUT:
        {
            // Copy from upstream MIDI source into our buffer for
            // caller retrieval via get_midi_output_events.
            n.midi_out_count = 0;
            n.midi_dropped   = 0;
            const MH_NodeId src_id
                = (!n.midi_srcs.empty()) ? n.midi_srcs[0] : -1;
            if (src_id < 0) break;
            const Node& s = g->nodes[(size_t) src_id];
            const MH_MidiEvent* src_evts = nullptr;
            int                 src_n    = 0;
            if (s.kind == MH_NODE_MIDI_INPUT)
            {
                src_evts = s.staged_midi_events;
                src_n    = s.staged_midi_count;
            }
            else
            {
                src_evts = s.midi_out_buf.empty()
                               ? nullptr : s.midi_out_buf.data();
                src_n    = s.midi_out_count;
            }
            const int cap = (int) n.midi_out_buf.size();
            const int to_copy = src_n < cap ? src_n : cap;
            for (int i = 0; i < to_copy; ++i)
                n.midi_out_buf[(size_t) i] = src_evts[i];
            n.midi_out_count = to_copy;
            n.midi_dropped   = s.midi_dropped + (src_n - to_copy);
            break;
        }

        case MH_NODE_MIDI_PROCESSOR:
        {
            n.midi_out_count = 0;
            n.midi_dropped   = 0;
            // Resolve upstream events (port 0).
            const MH_NodeId src_id
                = (!n.midi_srcs.empty()) ? n.midi_srcs[0] : -1;
            if (src_id < 0 || !n.has_outgoing_midi_edge) break;
            const Node& s = g->nodes[(size_t) src_id];
            const MH_MidiEvent* src_evts = nullptr;
            int src_n = 0;
            if (s.kind == MH_NODE_MIDI_INPUT)
            {
                src_evts = s.staged_midi_events;
                src_n    = s.staged_midi_count;
            }
            else
            {
                src_evts = s.midi_out_buf.empty()
                               ? nullptr : s.midi_out_buf.data();
                src_n    = s.midi_out_count;
            }

            const auto& px  = n.midi_processor_params;
            const auto& p   = px.base;
            const int   cap = (int) n.midi_out_buf.size();
            int         w   = 0;
            auto push = [&](const MH_MidiEvent& e) {
                if (w < cap) n.midi_out_buf[(size_t) w] = e;
                ++w;
            };
            for (int i = 0; i < src_n; ++i)
            {
                MH_MidiEvent e = src_evts[i];
                const unsigned char status_hi = (unsigned char)(e.status & 0xF0);
                const int channel             = e.status & 0x0F;
                const bool is_note_on  = (status_hi == 0x90);
                const bool is_note_off = (status_hi == 0x80);
                const bool is_sys      = ((unsigned char) e.status >= 0xF0);

                switch (p.op)
                {
                case MH_MIDI_OP_FILTER:
                {
                    if (is_sys) { push(e); break; }
                    // Channel filter applies to all channel-voice messages.
                    if (((p.channel_mask >> channel) & 1) == 0) break;
                    // Note range filter only applies to note on/off.
                    if (is_note_on || is_note_off)
                    {
                        const int note = e.data1 & 0x7F;
                        if (note < p.min_note || note > p.max_note) break;
                    }
                    push(e);
                    break;
                }
                case MH_MIDI_OP_TRANSPOSE:
                {
                    if (is_note_on || is_note_off)
                    {
                        const int new_note
                            = (e.data1 & 0x7F) + p.transpose_semitones;
                        if (new_note < 0 || new_note > 127) break;
                        e.data1 = (unsigned char) new_note;
                    }
                    push(e);
                    break;
                }
                case MH_MIDI_OP_VELOCITY_CURVE:
                {
                    if (is_note_on && e.data2 > 0)
                    {
                        const float norm = (float) (e.data2 & 0x7F) / 127.0f;
                        const float curved = std::pow(norm,
                            p.velocity_gamma > 0.0f ? p.velocity_gamma : 1.0f);
                        int v = (int) std::lround(curved * 127.0f);
                        if (v < 1)   v = 1;
                        if (v > 127) v = 127;
                        e.data2 = (unsigned char) v;
                    }
                    push(e);
                    break;
                }
                case MH_MIDI_OP_CHANNEL_MAP:
                {
                    if (is_sys) { push(e); break; }
                    const int to = px.channel_map[channel];
                    if (to < 0) break;
                    e.status = (unsigned char) (status_hi | to);
                    push(e);
                    break;
                }
                case MH_MIDI_OP_CC_MAP:
                {
                    if (status_hi == 0xB0 && (e.data1 & 0x7F) == px.src_cc)
                    {
                        const double t = (double) (e.data2 & 0x7F) / 127.0;
                        e.data1 = (unsigned char) px.dst_cc;
                        e.data2 = (unsigned char) std::lround(
                            px.out_min + (px.out_max - px.out_min) * t);
                    }
                    push(e);
                    break;
                }
                }
            }
            n.midi_out_count = (w < cap) ? w : cap;
            n.midi_dropped   = s.midi_dropped + (w - n.midi_out_count);
            break;
        }

        case MH_NODE_MIDI_MERGE:
        {
            n.midi_out_count = 0;
            n.midi_dropped   = 0;
            if (!n.has_outgoing_midi_edge) break;
            const int cap = (int) n.midi_out_buf.size();
            int w = 0;
            // Concatenate events from each input port, then stable
            // sort by sample_offset so downstream consumers see a
            // single ordered stream.
            for (int port = 0; port < n.num_midi_input_ports; ++port)
            {
                const MH_NodeId src_id = n.midi_srcs[(size_t) port];
                if (src_id < 0) continue;
                const Node& s = g->nodes[(size_t) src_id];
                n.midi_dropped += s.midi_dropped;
                const MH_MidiEvent* src_evts = nullptr;
                int src_n = 0;
                if (s.kind == MH_NODE_MIDI_INPUT)
                {
                    src_evts = s.staged_midi_events;
                    src_n    = s.staged_midi_count;
                }
                else
                {
                    src_evts = s.midi_out_buf.empty()
                                   ? nullptr : s.midi_out_buf.data();
                    src_n    = s.midi_out_count;
                }
                for (int i = 0; i < src_n; ++i)
                {
                    if (w < cap) n.midi_out_buf[(size_t) w] = src_evts[i];
                    ++w;
                }
            }
            const int kept = (w < cap) ? w : cap;
            // Stable sort by sample_offset (insertion sort -- typical
            // event counts per block are small and we want stability).
            for (int i = 1; i < kept; ++i)
            {
                MH_MidiEvent x = n.midi_out_buf[(size_t) i];
                int j = i - 1;
                while (j >= 0
                       && n.midi_out_buf[(size_t) j].sample_offset > x.sample_offset)
                {
                    n.midi_out_buf[(size_t) (j + 1)] = n.midi_out_buf[(size_t) j];
                    --j;
                }
                n.midi_out_buf[(size_t) (j + 1)] = x;
            }
            n.midi_out_count = kept;
            n.midi_dropped  += w - kept;
            break;
        }

        case MH_NODE_MIX:
        {
            const int ch = n.output_channels;
            auto& outvec = g->pool_ptrs[(size_t) id];
            for (int c = 0; c < ch; ++c)
                std::memset(outvec[(size_t) c], 0,
                            (size_t) nframes * sizeof(float));
            for (int port = 0; port < n.num_input_ports; ++port)
            {
                const auto& ref  = n.input_sources[(size_t) port];
                const float gain = n.mix_gains[(size_t) port];
                for (int c = 0; c < ch; ++c)
                {
                    const float* s;
                    if (ref.from_caller)
                        s = input_buffers[(size_t) ref.caller_index][c];
                    else
                        s = g->pool_ptrs[(size_t) ref.pool_index][(size_t) c];
                    float* dst = outvec[(size_t) c];
                    for (int i = 0; i < nframes; ++i) dst[i] += s[i] * gain;
                }
            }
            break;
        }

        case MH_NODE_PICK_CHANNEL:
        {
            const auto& ref = n.input_sources[0];
            const float* src;
            if (ref.from_caller)
                src = input_buffers[(size_t) ref.caller_index]
                                   [n.pick_channel_index];
            else
                src = g->pool_ptrs[(size_t) ref.pool_index]
                                  [(size_t) n.pick_channel_index];
            float* dst = g->pool_ptrs[(size_t) id][0];
            std::memcpy(dst, src, (size_t) nframes * sizeof(float));
            break;
        }

        case MH_NODE_DELAY:
        {
            const auto& ref = n.input_sources[0];
            const int   D   = n.delay_samples;
            const int   M   = n.delay_mask;
            for (int c = 0; c < n.output_channels; ++c)
            {
                float* ring = n.delay_ring.data() + (size_t) c * (size_t) (M + 1);
                float* dst  = g->pool_ptrs[(size_t) id][(size_t) c];
                int    w    = n.delay_write;
                if (n.delay_back_edge)
                {
                    // Every sample read was written in an earlier block,
                    // since D >= max_block_size >= nframes.
                    for (int i = 0; i < nframes; ++i)
                        dst[i] = ring[(w + i - D) & M];
                    continue;
                }
                const float* src = ref.from_caller
                    ? input_buffers[(size_t) ref.caller_index][c]
                    : g->pool_ptrs[(size_t) ref.pool_index][(size_t) c];
                for (int i = 0; i < nframes; ++i)
                {
                    ring[w] = flushSample(src[i]);
                    dst[i]  = ring[(w - D) & M];
                    w = (w + 1) & M;
                }
            }
            if (!n.delay_back_edge)
                n.delay_write = (n.delay_write + nframes) & M;
            break;
        }

        case MH_NODE_SIGNAL:
        {
            auto& outvec = g->pool_ptrs[(size_t) id];
            float* first = outvec[0];
            for (int i = 0; i < nframes; ++i)
            {
                const long long t = n.signal_pos + i;
                const long long local = n.signal_period > 0 ? t % n.signal_period : t;
                first[i] = (float) (n.signal_amp * signalSample(n, local, g->sample_rate));
            }
            for (int c = 1; c < n.output_channels; ++c)
                std::memcpy(outvec[(size_t) c], first, (size_t) nframes * sizeof(float));
            n.signal_pos += nframes;
            break;
        }

        case MH_NODE_MERGE_CHANNELS:
        {
            auto& outvec = g->pool_ptrs[(size_t) id];
            for (int port = 0; port < n.num_input_ports; ++port)
            {
                const auto& ref = n.input_sources[(size_t) port];
                const float* src;
                if (ref.from_caller)
                    src = input_buffers[(size_t) ref.caller_index][0];
                else
                    src = g->pool_ptrs[(size_t) ref.pool_index][0];
                std::memcpy(outvec[(size_t) port], src,
                            (size_t) nframes * sizeof(float));
            }
            break;
        }
        }
    }
    // Back-edge delays take their input now that every node has run.
    for (MH_NodeId id : g->back_delays)
    {
        Node& n = g->nodes[(size_t) id];
        const auto& ref = n.input_sources[0];
        const int M = n.delay_mask;
        for (int c = 0; c < n.output_channels; ++c)
        {
            float* ring = n.delay_ring.data() + (size_t) c * (size_t) (M + 1);
            const float* src = ref.from_caller
                ? input_buffers[(size_t) ref.caller_index][c]
                : g->pool_ptrs[(size_t) ref.pool_index][(size_t) c];
            for (int i = 0; i < nframes; ++i)
                ring[(n.delay_write + i) & M] = flushSample(src[i]);
        }
        n.delay_write = (n.delay_write + nframes) & M;
    }

    // Clear pending MIDI / automation -- callers must re-stage
    // every block. MIDI_INPUT staging is also borrowed-pointer state
    // and must be re-staged each block. Note: MIDI_OUTPUT counts are
    // intentionally preserved until the caller drains them.
    for (auto& pm : g->pending_midi) { pm.events = nullptr; pm.count = 0; }
    for (auto& pa : g->pending_auto) { pa.changes = nullptr; pa.count = 0; }
    for (auto& node : g->nodes)
    {
        if (node.kind == MH_NODE_MIDI_INPUT)
        {
            node.staged_midi_events = nullptr;
            node.staged_midi_count  = 0;
        }
    }
    g->frames_rendered.fetch_add(nframes, std::memory_order_relaxed);
    return 1;
}

extern "C" int mh_graph_get_node_time(MH_PluginGraph* g, MH_NodeId node,
                                      double* seconds_out, long long* frames_out)
{
    if (g == nullptr || !g->compiled || !inRange(node, (int) g->nodes.size())) return 0;
    if (seconds_out != nullptr)
        *seconds_out = (double) g->node_ns[(size_t) node].load(std::memory_order_relaxed) * 1e-9;
    if (frames_out != nullptr)
        *frames_out = g->frames_rendered.load(std::memory_order_relaxed);
    return 1;
}

extern "C" int mh_graph_num_nodes(MH_PluginGraph* g)
{ return g ? (int) g->nodes.size() : 0; }

extern "C" int mh_graph_num_input_nodes(MH_PluginGraph* g)
{ return g ? (int) g->input_nodes_.size() : 0; }

extern "C" int mh_graph_num_output_nodes(MH_PluginGraph* g)
{ return g ? (int) g->output_nodes_.size() : 0; }

extern "C" int mh_graph_is_compiled(MH_PluginGraph* g)
{ return (g && g->compiled) ? 1 : 0; }
