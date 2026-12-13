// minihost_chain.h
// Plugin chaining support for minihost
//
// Thread Safety:
//   - mh_chain_process, mh_chain_process_midi_io: Call from audio thread only.
//     These functions do NOT lock to avoid blocking the realtime audio thread.
//   - All other functions are thread-safe and can be called from any thread.
//
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Forward declarations
typedef struct MH_Plugin MH_Plugin;
typedef struct MH_MidiEvent MH_MidiEvent;
typedef struct MH_SysExPool MH_SysExPool;
typedef struct MH_PluginChain MH_PluginChain;

// Sample-accurate parameter automation for plugin chains
typedef struct MH_ChainParamChange {
    int sample_offset;   // sample position within block (0 to nframes-1)
    int plugin_index;    // which plugin in the chain (0-based)
    int param_index;     // parameter index on that plugin
    float value;         // normalized value (0.0 to 1.0)
} MH_ChainParamChange;

// Create a plugin chain from an array of plugins.
// All plugins must have the same sample rate.
// The chain takes ownership references to the plugins - they must remain valid
// while the chain is in use, but will not be closed when the chain is closed.
//
// plugins: array of plugin pointers (first plugin receives MIDI, output flows sequentially)
// num_plugins: number of plugins in the array (must be > 0)
// err_buf: buffer to receive error message on failure
// err_buf_size: size of error buffer
//
// Returns NULL on failure (e.g., empty array, sample rate mismatch, the same
// plugin twice: it would be processed twice per block). A plugin shared
// with another chain or graph is not detected.
MH_PluginChain* mh_chain_create(MH_Plugin** plugins, int num_plugins,
                                 char* err_buf, size_t err_buf_size);

// Close the chain and free resources.
// Does NOT close the individual plugins - caller is responsible for those.
void mh_chain_close(MH_PluginChain* chain);

// Process audio through the chain (no MIDI).
// Input goes to the first plugin, output comes from the last plugin.
// Audio flows sequentially through all plugins.
//
// inputs: input audio buffers [channel][nframes] (can be NULL for silence)
// outputs: output audio buffers [channel][nframes] (can be NULL to discard)
// nframes: number of frames to process
//
// Returns 1 on success, 0 on failure
int mh_chain_process(MH_PluginChain* chain,
                     const float* const* inputs,
                     float* const* outputs,
                     int nframes);

// Process audio through the chain with MIDI I/O.
//
// Audio flows sequentially through all plugins. MIDI flows alongside it:
// midi_in enters the first plugin that accepts MIDI, and every plugin
// declaring produces_midi=1 replaces the stream with its own output for
// the plugins after it. That is what makes a MIDI-effect chain work --
// arpeggiator -> instrument, or chorder -> arpeggiator -> instrument.
//
// A plugin declaring produces_midi=0 ends the stream: plugins after it
// receive no MIDI, whether or not it accepted any. JUCE treats anything
// left in the MIDI buffer as the plugin's output, but a plugin
// answering producesMidi() == false has stated it emits none, so
// leftovers are input it did not clear; passing them on would retrigger
// a downstream instrument. The practical consequence is that MIDI
// effects must come first: in [midi_fx, audio_fx, instrument] the audio
// effect ends the stream and the instrument stays silent. Order it
// [midi_fx, instrument, audio_fx] instead, which is the arrangement
// that makes audio sense anyway. A plugin with accepts_midi=0 is handed
// no MIDI regardless.
//
// At most 4096 events carry from one plugin to the next in a block;
// beyond that the excess is dropped rather than allocating on the audio
// thread. mh_chain_get_midi_dropped reports how many.
//
// inputs: input audio buffers (can be NULL)
// outputs: output audio buffers (can be NULL)
// nframes: number of frames to process
// midi_in: input MIDI events entering the chain
// num_midi_in: number of input MIDI events
// midi_out: buffer receiving the MIDI that leaves the LAST plugin (can
//           be NULL). Empty unless that plugin has produces_midi=1.
// midi_out_capacity: size of midi_out buffer
// num_midi_out: receives actual number of output events (can be NULL)
//
// Returns 1 on success, 0 on failure
int mh_chain_process_midi_io(MH_PluginChain* chain,
                             const float* const* inputs,
                             float* const* outputs,
                             int nframes,
                             const MH_MidiEvent* midi_in,
                             int num_midi_in,
                             MH_MidiEvent* midi_out,
                             int midi_out_capacity,
                             int* num_midi_out);

// MIDI events the last mh_chain_process_midi_io / mh_chain_process_auto call
// dropped: between plugins past the 4096-event stage capacity, past the
// caller's midi_out_capacity, or SysEx a plugin could not resolve or store
// (see mh_get_sysex_dropped). Call from the thread that processes.
int mh_chain_get_midi_dropped(MH_PluginChain* chain);

// mh_chain_process_midi_io and mh_chain_process_auto with a SysEx pool for
// this call, which every plugin in the chain uses (see MH_SysExPool in
// minihost.h). NULL is the same as the plain function, which drops SysEx.
int mh_chain_process_midi_io_pool(MH_PluginChain* chain,
                                  const float* const* inputs,
                                  float* const* outputs,
                                  int nframes,
                                  const MH_MidiEvent* midi_in,
                                  int num_midi_in,
                                  MH_MidiEvent* midi_out,
                                  int midi_out_capacity,
                                  int* num_midi_out,
                                  MH_SysExPool* pool);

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
                               MH_SysExPool* pool);

// Get total latency of the chain in samples (sum of all plugin latencies).
int mh_chain_get_latency_samples(MH_PluginChain* chain);

// Get number of plugins in the chain.
int mh_chain_get_num_plugins(MH_PluginChain* chain);

// Get a plugin from the chain by index.
// Returns NULL if index is out of range.
MH_Plugin* mh_chain_get_plugin(MH_PluginChain* chain, int index);

// Get the number of input channels (from first plugin).
int mh_chain_get_num_input_channels(MH_PluginChain* chain);

// Get the number of output channels (from last plugin).
int mh_chain_get_num_output_channels(MH_PluginChain* chain);

// Get the sample rate (all plugins in chain have the same rate).
double mh_chain_get_sample_rate(MH_PluginChain* chain);

// Get the maximum block size the chain can process.
int mh_chain_get_max_block_size(MH_PluginChain* chain);

// Reset all plugins in the chain (clears delay lines, reverb tails, etc.).
// Returns 1 on success, 0 on failure
int mh_chain_reset(MH_PluginChain* chain);

// Set non-realtime mode for all plugins in the chain.
// Returns 1 on success, 0 on failure
int mh_chain_set_non_realtime(MH_PluginChain* chain, int non_realtime);

// Process audio through the chain with sample-accurate parameter automation.
// param_changes: array of parameter changes sorted by sample_offset
// num_param_changes: number of parameter changes
// Splits processing at change points for sample-accurate automation.
// MIDI routing matches mh_chain_process_midi_io: it enters the first
// plugin that accepts MIDI and is carried onward by producing plugins.
//
// Returns 1 on success, 0 on failure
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
                           int num_param_changes);

// Get total tail length of the chain in seconds: the sum of its plugins'
// tails. In series each plugin rings on the tail of the one before it, so a
// 2 s delay into a 3 s reverb decays over about 5 s.
double mh_chain_get_tail_seconds(MH_PluginChain* chain);

// Per-plugin dry/wet mix.
// mix is clamped to [0.0, 1.0]:
//   1.0 (default) = full wet (plugin output passes through unchanged)
//   0.0           = full dry (plugin output is bypassed; the plugin's
//                   input is forwarded to the next stage instead)
//   0.5           = equal blend
//
// Restriction: a plugin's input and output channel counts must match
// for mix to be enabled (the dry signal needs to align with the wet
// signal channel-for-channel). Plugins where in_ch != out_ch are
// permanently locked at mix=1.0; set_mix returns 0 in that case.
//
// Applied to all chain process variants (mh_chain_process,
// mh_chain_process_midi_io, mh_chain_process_auto).
//
// The dry path is delayed by the plugin's current latency, read each
// block, so the blend does not comb-filter and the chain's latency is the
// same at any mix. The first mix below 1.0 allocates the delay line, up to
// 1 s at the chain's sample rate; a plugin whose latency exceeds that is
// refused, and one that grows past it later is matched only up to it.
//
// Returns 1 on success, 0 on failure (NULL chain, index out of range,
// non-matching channel counts, or latency over 1 s with mix below 1.0).
int mh_chain_set_mix(MH_PluginChain* chain, int plugin_index, float mix);

// Get the current mix value for a plugin in the chain.
// Returns the mix value [0.0, 1.0] on success, or -1.0 on failure
// (NULL chain or index out of range).
float mh_chain_get_mix(MH_PluginChain* chain, int plugin_index);

#ifdef __cplusplus
}
#endif
