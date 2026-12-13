// minihost_graph_v2.h
//
// NOTE: the file name is retained for git history; as of ABI 2.0.0 the
// symbols here are the mh_graph_* / MH_PluginGraph family (Python:
// PluginGraph). The parallel "bus" lives in minihost_graph.h (mh_bus_* /
// MH_PluginBus; Python: PluginBus).
//
// General-DAG graph executor for minihost. v1 scope:
//
//   - Plugin nodes (wrapping an existing MH_Plugin*).
//   - Built-in non-plugin nodes: input, output, mix.
//   - Block-level scheduling via Kahn topological sort.
//   - One edge per (dst_node, dst_port); fan-out from a source is
//     allowed. Fan-in requires an explicit mix node.
//   - Channel-count validation at connect / compile time.
//   - Per-node output buffer pool, allocation-free after compile.
//   - Per-node parameter automation (MH_ParamChange lists) via
//     mh_graph_set_node_automation.
//   - MIDI routing: dedicated MIDI_INPUT / MIDI_OUTPUT node kinds and
//     a separate MIDI edge list (mh_graph_connect_midi). One MIDI
//     edge per dst node; fan-out allowed. Plugin nodes accept MIDI on
//     an implicit MIDI input port (when accepts_midi=1) and produce
//     MIDI on an implicit MIDI output port (when produces_midi=1).
//   - Latency compensation at fan-in: inputs that arrive earlier are
//     delayed to match. Follows each plugin's reported latency block by
//     block, up to 32768 samples. MIDI is not compensated.
//   - Feedback loops only through a delay node of at least
//     max_block_size samples (mh_graph_add_delay).
//
// Threading:
//   - mh_graph_render_block: audio-thread-only, no internal lock.
//   - All other functions: thread-safe (do not call concurrently
//     with render_block on the same graph).
//
// The existing MH_PluginBus (parallel-branches-summed) is unchanged
// and remains the right tool for that specific shape.

#pragma once

#include "minihost.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MH_PluginGraph MH_PluginGraph;

typedef enum MH_NodeKind {
    MH_NODE_PLUGIN          = 0,
    MH_NODE_INPUT           = 1,
    MH_NODE_OUTPUT          = 2,
    MH_NODE_MIX             = 3,
    MH_NODE_MIDI_INPUT      = 4,
    MH_NODE_MIDI_OUTPUT     = 5,
    MH_NODE_PICK_CHANNEL    = 6,
    MH_NODE_MERGE_CHANNELS  = 7,
    MH_NODE_MIDI_PROCESSOR  = 8,
    MH_NODE_MIDI_MERGE      = 9,
    MH_NODE_DELAY           = 10,
    MH_NODE_SIGNAL          = 11,
} MH_NodeKind;

typedef enum MH_SignalType {
    MH_SIGNAL_SINE    = 0,
    MH_SIGNAL_NOISE   = 1,
    MH_SIGNAL_SWEEP   = 2,
    MH_SIGNAL_IMPULSE = 3,
} MH_SignalType;

// Configuration for an MH_NODE_SIGNAL. `type` selects which fields
// below apply; the rest are ignored. Every channel carries the same
// signal. Time starts at frame 0 at compile.
//
// SINE: sine at `freq` Hz, 0 < freq <= sample_rate / 2.
// NOISE: white noise, uniform in [-level, level], from xorshift32
//   seeded with `seed` (0 is treated as 1).
// SWEEP: exponential sine sweep from `f0` to `f1` Hz (each in
//   (0, sample_rate / 2], f0 != f1) over `length_seconds` (> 0), then
//   silence.
// IMPULSE: one sample at full level, then silence.
//
// All: `level_db` is the peak level in dBFS (finite, <= 0).
// `repeat_seconds` > 0 restarts the signal every that many seconds,
// rounded to whole samples; 0 plays it once.
typedef struct MH_SignalParams {
    MH_SignalType type;
    double        level_db;
    double        freq;
    double        f0;
    double        f1;
    double        length_seconds;
    double        repeat_seconds;
    unsigned int  seed;
} MH_SignalParams;

// Longest delay mh_graph_add_delay accepts, in samples. 21.8 s at 48 kHz.
#define MH_GRAPH_MAX_DELAY_SAMPLES (1 << 20)

typedef enum MH_MidiOp {
    MH_MIDI_OP_FILTER          = 0,
    MH_MIDI_OP_TRANSPOSE       = 1,
    MH_MIDI_OP_VELOCITY_CURVE  = 2,
    // The ops below need mh_graph_add_midi_processor_ex /
    // mh_graph_set_midi_processor_params_ex (MH_MidiProcessorParamsEx).
    MH_MIDI_OP_CHANNEL_MAP     = 3,
    MH_MIDI_OP_CC_MAP          = 4,
} MH_MidiOp;

// Configuration for an MH_NODE_MIDI_PROCESSOR. The `op` field selects
// which fields below apply; the rest are ignored.
//
// FILTER: pass events through unchanged when:
//   - For Note On/Off (status nibble 0x80/0x90): channel bit in
//     `channel_mask` is set AND data1 (note) is in
//     [min_note, max_note]. Other channel-voice messages (CC,
//     program change, pitch bend, aftertouch) only check channel.
//     System messages (status >= 0xF0) pass through unchanged.
// TRANSPOSE: add `transpose_semitones` to data1 for Note On/Off
//   only. Out-of-range results (<0 or >127) drop the event.
// VELOCITY_CURVE: for Note On with non-zero velocity, remap
//   data2 := round(pow(data2/127, velocity_gamma) * 127), clamped
//   to [1, 127]. Note On with velocity=0 (a Note Off in disguise)
//   passes through unchanged.
typedef struct MH_MidiProcessorParams {
    MH_MidiOp op;
    // FILTER:
    int   min_note;             // 0..127 inclusive (default 0)
    int   max_note;             // 0..127 inclusive (default 127)
    int   channel_mask;         // bit i = pass channel i (default 0xFFFF)
    // TRANSPOSE:
    int   transpose_semitones;  // signed, e.g. -12..+12
    // VELOCITY_CURVE:
    float velocity_gamma;       // 1.0 = identity, <1 = compress, >1 = expand
} MH_MidiProcessorParams;

// Parameters for every MH_MidiOp, for the _ex functions. `base` holds the
// op and the fields of the first three ops.
//
// CHANNEL_MAP: channel_map[i] is the output channel (0..15) of events on
//   input channel i, or -1 to drop them. Applies to channel-voice
//   messages; system messages pass through unchanged.
// CC_MAP: a Control Change number `src_cc` becomes `dst_cc`, its value
//   scaled linearly from 0..127 to out_min..out_max, rounded to nearest
//   (out_min > out_max inverts). All four in 0..127. Other events pass
//   through unchanged.
//
// MH_MidiProcessorParams is passed by value, so appending these fields
// to it would change how existing binaries pass it; hence a new struct.
typedef struct MH_MidiProcessorParamsEx {
    MH_MidiProcessorParams base;
    int channel_map[16];
    int src_cc;
    int dst_cc;
    int out_min;
    int out_max;
} MH_MidiProcessorParamsEx;

// Opaque node handle. Returned by add_* in topological-add order.
typedef int MH_NodeId;

// Create a graph configured for a fixed max block size and sample
// rate. Plugin nodes added later must be opened at this sample rate
// and accept up to max_block_size frames per process call.
//
// Returns NULL on failure; err_buf receives a message.
MH_PluginGraph* mh_graph_create(int max_block_size,
                               double sample_rate,
                               char* err_buf, size_t err_buf_size);

// Close the graph. Does NOT close any MH_Plugin nodes -- those remain
// owned by the caller.
void mh_graph_close(MH_PluginGraph* g);

// Add a plugin node. The graph borrows the MH_Plugin*; caller keeps
// it alive until after mh_graph_close. Plugin's input + output
// channel counts (from mh_get_info) drive edge validation.
//
// Returns the new node id (>= 0) or -1 on failure, including when p is
// already a node of this graph (it would be processed twice per block).
MH_NodeId mh_graph_add_plugin(MH_PluginGraph* g, MH_Plugin* p,
                                 char* err_buf, size_t err_buf_size);

// Add an input node: produces `channels` channels from a caller-
// supplied buffer at render time.
MH_NodeId mh_graph_add_input(MH_PluginGraph* g, int channels,
                                char* err_buf, size_t err_buf_size);

// Add an output node: consumes `channels` channels, writes to a
// caller-supplied buffer at render time.
MH_NodeId mh_graph_add_output(MH_PluginGraph* g, int channels,
                                 char* err_buf, size_t err_buf_size);

// Add a mix node: sums `num_inputs` inputs (each `channels` channels)
// with per-input gains (default 1.0) into one `channels`-channel
// output. Use mh_graph_set_mix_gain to override gains. With 0 inputs
// it outputs silence.
MH_NodeId mh_graph_add_mix(MH_PluginGraph* g,
                              int num_inputs, int channels,
                              char* err_buf, size_t err_buf_size);

// Add a pick-channel node: extracts a single channel from an
// `in_channels`-channel input and outputs it as a 1-channel signal.
// channel_index must be in [0, in_channels). Used to feed mono-only
// plugins (or per-channel processing chains) from a stereo source
// without an upstream mono-reducer plugin.
//
// Topology:
//   - One input port (port 0): in_channels channels.
//   - One output port (port 0): 1 channel.
MH_NodeId mh_graph_add_pick_channel(MH_PluginGraph* g,
                                       int in_channels, int channel_index,
                                       char* err_buf, size_t err_buf_size);

// Add a merge-channels node: interleaves `out_channels` separate
// 1-channel inputs into one `out_channels`-channel output. The dst
// port (0..out_channels-1) selects which output channel that input
// feeds. Distinct from `mix`, which sums all inputs into one signal.
//
// Topology:
//   - out_channels input ports (port i: 1 channel, becomes channel i
//     of the output).
//   - One output port (port 0): out_channels channels.
MH_NodeId mh_graph_add_merge_channels(MH_PluginGraph* g, int out_channels,
                                         char* err_buf, size_t err_buf_size);

// Add a MIDI processor node: applies params.op (filter / transpose /
// velocity_curve) to events flowing from its single MIDI input port
// (port 0) to its single MIDI output port. Defaults for unused
// fields can be left zero -- the op selects which fields matter.
MH_NodeId mh_graph_add_midi_processor(MH_PluginGraph* g,
                                         MH_MidiProcessorParams params,
                                         char* err_buf, size_t err_buf_size);

// Replace the params on a MIDI processor node. The op can change
// post-add but the node kind stays MH_NODE_MIDI_PROCESSOR. The audio
// thread reads params each block; updating from another thread
// while render_block is in flight is undefined (callers should
// serialize, e.g. via LiveEngine's start/stop or message-thread
// cadence). Returns 0 for a bad node, or for params add_midi_processor
// would reject.
int mh_graph_set_midi_processor_params(MH_PluginGraph* g, MH_NodeId node,
                                          MH_MidiProcessorParams params);

// As mh_graph_add_midi_processor and mh_graph_set_midi_processor_params,
// for every op. The plain functions reject CHANNEL_MAP and CC_MAP.
MH_NodeId mh_graph_add_midi_processor_ex(MH_PluginGraph* g,
                                         const MH_MidiProcessorParamsEx* params,
                                         char* err_buf, size_t err_buf_size);
int mh_graph_set_midi_processor_params_ex(MH_PluginGraph* g, MH_NodeId node,
                                          const MH_MidiProcessorParamsEx* params);

// Add a MIDI merge node: concatenates events from `num_inputs`
// separate MIDI input ports (0..num_inputs-1) into one output
// stream, sorted by sample_offset (stable across ports). The
// canonical fan-in primitive for MIDI; pair with
// mh_graph_connect_midi_port to wire each source. With 0 inputs it
// emits no events.
MH_NodeId mh_graph_add_midi_merge(MH_PluginGraph* g, int num_inputs,
                                     char* err_buf, size_t err_buf_size);

// Add a delay node: one input port and one output, both `channels`
// channels; the output is the input `samples` samples earlier
// (0 <= samples <= MH_GRAPH_MAX_DELAY_SAMPLES).
//
// A delay of at least the graph's max_block_size samples does not order
// the schedule: its output for a block was written in earlier blocks,
// so it may close a cycle (a feedback loop). A shorter delay is an
// ordinary node, and a cycle through it fails compile.
//
// Non-finite input samples, and samples smaller in magnitude than 1e-30,
// are stored as 0, so a NaN cannot circulate in a loop and a decaying
// loop does not reach denormals. The delay is intentional, so latency
// compensation does not count it.
MH_NodeId mh_graph_add_delay(MH_PluginGraph* g, int channels, int samples,
                             char* err_buf, size_t err_buf_size);

// Add a signal node: a `channels`-channel test signal source with no
// inputs. See MH_SignalParams. The graph copies *params.
MH_NodeId mh_graph_add_signal(MH_PluginGraph* g, int channels,
                              const MH_SignalParams* params,
                              char* err_buf, size_t err_buf_size);

// Add a MIDI input node: produces a per-block MIDI event stream
// supplied by the caller via mh_graph_set_midi_input_events.
// Has no audio I/O. Cannot be a destination of any edge.
MH_NodeId mh_graph_add_midi_input(MH_PluginGraph* g,
                                     char* err_buf, size_t err_buf_size);

// Add a MIDI output node: consumes a MIDI stream from upstream and
// stores it for retrieval via mh_graph_get_midi_output_events.
// Has no audio I/O. Has one MIDI input "port" (port 0).
MH_NodeId mh_graph_add_midi_output(MH_PluginGraph* g,
                                      char* err_buf, size_t err_buf_size);

// Connect src.out[src_port] -> dst.in[dst_port].
//
// Port semantics:
//   - All nodes have output port 0 only. src_port must be 0.
//   - plugin / output: input port 0 only. dst_port must be 0.
//   - mix: input ports 0 .. num_inputs-1.
//   - input nodes have no inputs and cannot be a dst.
//
// One edge per (dst_node, dst_port): reconnecting overwrites the
// existing edge. Fan-out from a source is allowed.
//
// Returns 1 on success, 0 on failure (err_buf describes the error:
// bad node ids, bad ports, channel-count mismatch, etc.).
int mh_graph_connect(MH_PluginGraph* g,
                        MH_NodeId src, int src_port,
                        MH_NodeId dst, int dst_port,
                        char* err_buf, size_t err_buf_size);

// Bypass a plugin node: its audio input is copied to its output (output
// channels past the input's are silent), its MIDI input passes through as
// its MIDI output, and it adds no latency. Call before compile. Returns 1 on success, 0 if the node
// is not a plugin or the graph is already compiled.
int mh_graph_set_node_bypass(MH_PluginGraph* g, MH_NodeId node, int bypass);

// Set the per-input gain on a mix node (default 1.0). Linear gain.
// Returns 1 on success, 0 on failure.
int mh_graph_set_mix_gain(MH_PluginGraph* g, MH_NodeId mix_node,
                             int input_index, float gain);

// Connect a MIDI edge: src.midi_out -> dst.midi_in[dst_port=0].
// Convenience wrapper around mh_graph_connect_midi_port; the
// destination port is always 0 for non-MIDI_MERGE consumers.
//
// Valid src kinds:
//   - MH_NODE_MIDI_INPUT
//   - MH_NODE_MIDI_PROCESSOR
//   - MH_NODE_MIDI_MERGE
//   - MH_NODE_PLUGIN with produces_midi=1
// Valid dst kinds:
//   - MH_NODE_PLUGIN with accepts_midi=1
//   - MH_NODE_MIDI_OUTPUT
//   - MH_NODE_MIDI_PROCESSOR
//   - MH_NODE_MIDI_MERGE  (use mh_graph_connect_midi_port to pick a
//     specific input port; this function uses port 0)
//
// One MIDI edge per (dst node, dst port). Fan-out from a source is
// allowed. MIDI edges contribute to topological ordering the same
// way audio edges do.
int mh_graph_connect_midi(MH_PluginGraph* g,
                             MH_NodeId src, MH_NodeId dst,
                             char* err_buf, size_t err_buf_size);

// Connect a MIDI edge to a specific dst_port. Required for
// MH_NODE_MIDI_MERGE; other dst kinds accept only dst_port == 0.
int mh_graph_connect_midi_port(MH_PluginGraph* g,
                                  MH_NodeId src, MH_NodeId dst,
                                  int dst_port,
                                  char* err_buf, size_t err_buf_size);

// Compile: validate topology (acyclic apart from edges into delay nodes
// of at least max_block_size samples, all required inputs connected,
// channel counts match across edges), produce a topological schedule,
// and allocate the per-node output buffer pool.
//
// After compile succeeds, no further add_* / connect calls are
// permitted (they return 0). Re-compile is not supported in v1.
//
// Returns 1 on success, 0 on failure.
int mh_graph_compile(MH_PluginGraph* g, char* err_buf, size_t err_buf_size);

// Render one block.
//
//   input_buffers[i][c] = pointer to the c-th channel of the i-th
//   input node (in the order add_input was called). Each pointer
//   must address at least nframes valid frames.
//
//   output_buffers[i][c] = pointer to the c-th channel of the i-th
//   output node. Each pointer must address writeable storage for at
//   least nframes frames.
//
// nframes must satisfy 0 < nframes <= max_block_size.
//
// Returns 1 on success, 0 on failure (e.g. graph not compiled,
// nframes out of range, plugin process failure).
int mh_graph_render_block(MH_PluginGraph* g,
                             const float* const* const* input_buffers,
                             int num_input_nodes,
                             float* const* const* output_buffers,
                             int num_output_nodes,
                             int nframes);

// Stage sample-accurate parameter automation for a plugin node. The
// graph borrows the changes pointer until the next render_block call;
// the caller keeps it alive that long. Cleared after each
// render_block. Plugin nodes with automation set are dispatched via
// `mh_process_auto` (rather than `mh_process` / `mh_process_midi`).
//
// MIDI + automation combine: if both are set on a node, automation
// applies and the MIDI events are passed alongside.
//
// Returns 1 on success, 0 if node is not a plugin / out of range.
int mh_graph_set_node_automation(MH_PluginGraph* g, MH_NodeId node,
                                    const MH_ParamChange* changes,
                                    int num_changes);

// Stage MIDI events to deliver to a plugin node on the next
// mh_graph_render_block call. The graph borrows the events
// pointer until render_block returns; the caller must keep it alive
// until then. Cleared automatically after render_block.
//
// Pass num_events=0 (or events=NULL) to clear without setting.
//
// If the plugin has an incoming MIDI edge, the edge takes precedence
// and events staged via this function are ignored for that block.
// This API remains for callers that drive a plugin directly without
// a MIDI graph topology (e.g. legacy live-engine integrations).
//
// Must NOT be called concurrently with render_block on the same
// graph. LiveEngine serializes both on its audio thread.
//
// Returns 1 on success, 0 if node is not a plugin or is out of range.
int mh_graph_set_node_midi(MH_PluginGraph* g, MH_NodeId node,
                              const MH_MidiEvent* events,
                              int num_events);

// Stage MIDI events on a MIDI_INPUT node for the next render_block
// call. Borrowed pointer; the caller must keep it alive until
// render_block returns. Cleared automatically afterward.
//
// Returns 1 on success, 0 if node is not a MIDI_INPUT or out of range.
int mh_graph_set_midi_input_events(MH_PluginGraph* g, MH_NodeId node,
                                      const MH_MidiEvent* events,
                                      int num_events);

// Events a MIDI output, processor, merge or MIDI-producing plugin node
// retains per block; later events are dropped.
#define MH_GRAPH_MIDI_OUTPUT_CAPACITY 1024

// After render_block, drain the events that flowed into a MIDI_OUTPUT
// node. On return, *num_events_out is the number of events the node
// holds (at most MH_GRAPH_MIDI_OUTPUT_CAPACITY); min(that, capacity) are
// written into `out_buf`. Events already dropped are reported by
// mh_graph_get_midi_output_dropped.
//
// Must be called after render_block returns and before the next
// render_block call. Pass out_buf=NULL with capacity=0 to query the
// count only.
//
// Returns 1 on success, 0 if node is not a MIDI_OUTPUT or out of
// range.
int mh_graph_get_midi_output_events(MH_PluginGraph* g, MH_NodeId node,
                                       MH_MidiEvent* out_buf,
                                       int capacity,
                                       int* num_events_out);

// The SysEx pool every plugin node uses (see MH_SysExPool in minihost.h);
// NULL, the default, drops SysEx. The caller clears it before staging a
// block's input events and reads output messages from it after
// render_block. SysEx events pass MIDI processor and merge nodes unchanged.
// Unlike chains and buses, a graph keeps the pool between calls, because
// input is staged before render_block. It must outlive the attachment.
int mh_graph_set_sysex_pool(MH_PluginGraph* g, MH_SysExPool* pool);

// Events dropped this block at a MIDI_OUTPUT node or any MIDI node
// upstream of it, plugins included, because a node held
// MH_GRAPH_MIDI_OUTPUT_CAPACITY already, or SysEx a plugin could not
// resolve or store (see mh_get_sysex_dropped).
//
// Same call window as mh_graph_get_midi_output_events. Returns 1 on
// success, 0 if node is not a MIDI_OUTPUT or out of range.
int mh_graph_get_midi_output_dropped(MH_PluginGraph* g, MH_NodeId node,
                                        int* dropped_out);

// Load metering. *seconds_out: wall-clock time spent processing `node`
// since compile (plugin nodes; 0 for others). *frames_out: frames the graph
// has rendered since compile. Their ratio over an interval is the node's
// share of the real-time budget. Safe on any thread while rendering.
// Either pointer may be NULL. Returns 1 on success, 0 for an uncompiled
// graph or a bad node.
int mh_graph_get_node_time(MH_PluginGraph* g, MH_NodeId node,
                           double* seconds_out, long long* frames_out);

// Introspection.
int mh_graph_num_nodes(MH_PluginGraph* g);
int mh_graph_num_input_nodes(MH_PluginGraph* g);
int mh_graph_num_output_nodes(MH_PluginGraph* g);
int mh_graph_is_compiled(MH_PluginGraph* g);

#ifdef __cplusplus
}
#endif
