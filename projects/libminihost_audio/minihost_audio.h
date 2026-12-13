// minihost_audio.h
// Real-time audio playback using miniaudio
//
// Thread Safety:
//   - mh_audio_open/close: Call from any thread, not thread-safe with each other
//   - mh_audio_start/stop: Call from any thread, thread-safe
//   - mh_audio_is_playing: Call from any thread, thread-safe
//   - mh_audio_get_*: Call from any thread, thread-safe after open
//   - The audio callback runs on the audio thread and only calls mh_process
//
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Forward declarations - require minihost.h/minihost_chain.h for actual use
typedef struct MH_Plugin MH_Plugin;
typedef struct MH_TransportInfo MH_TransportInfo;
typedef struct MH_PluginChain MH_PluginChain;

typedef struct MH_AudioDevice MH_AudioDevice;

// Distinct parameters the audio thread will apply in one block.
//
// The bound is on distinct parameters, not on writes: the drain coalesces, so
// a fader emitting hundreds of values inside one block occupies one slot. A
// block that changes more than this many *different* parameters is a preset
// load rather than a gesture, and the excess is applied on the next block.
#define MH_AUDIO_MAX_PARAM_CHANGES 64

typedef struct MH_AudioConfig {
    double sample_rate;      // 0 = use device default
    int buffer_frames;       // 0 = auto (~256-512 depending on platform); max 1 << 20
    int output_channels;     // 0 = use plugin's output channel count
    int midi_input_port;     // -1 = none, >= 0 = MIDI input port index
    int midi_output_port;    // -1 = none, >= 0 = MIDI output port index
    int capture;             // 0 = playback only, 1 = duplex (capture + playback)
    int playback_device_index; // -1 = system default, >= 0 = index into mh_audio_enumerate_playback_devices()
    int capture_device_index;  // -1 = system default, >= 0 = index into mh_audio_enumerate_capture_devices()
} MH_AudioConfig;

// Audio device descriptor returned by enumeration functions.
typedef struct MH_AudioDeviceInfo {
    char name[256];
    int is_default;  // 1 if this is the system default device
} MH_AudioDeviceInfo;

// Enumerate available audio playback (output) devices.
// out_devices: optional buffer to receive device info (may be NULL to count only)
// max_devices: capacity of out_devices buffer (0 to count only)
// Returns total number of devices available (may exceed max_devices), or -1 on error.
int mh_audio_enumerate_playback_devices(MH_AudioDeviceInfo* out_devices, int max_devices);

// Enumerate available audio capture (input) devices.
// See mh_audio_enumerate_playback_devices for semantics.
int mh_audio_enumerate_capture_devices(MH_AudioDeviceInfo* out_devices, int max_devices);

// Input callback for effects (called from audio thread)
// Provides input audio to be processed by the plugin
// buffer: non-interleaved audio buffers [channel][frame]
// nframes: number of frames to fill
// user_data: user-provided context pointer
typedef void (*MH_AudioInputCallback)(float* const* buffer, int nframes, void* user_data);

// Open an audio device for real-time playback through a plugin
// plugin: the plugin to process audio (must remain valid while device is open)
// config: optional configuration (NULL for defaults)
// err_buf: buffer to receive error message on failure
// err_buf_size: size of error buffer
// Returns NULL on failure
MH_AudioDevice* mh_audio_open(MH_Plugin* plugin, const MH_AudioConfig* config,
                               char* err_buf, size_t err_buf_size);

// Open an audio device for real-time playback through a plugin chain
// chain: the plugin chain to process audio (must remain valid while device is open)
// config: optional configuration (NULL for defaults)
// err_buf: buffer to receive error message on failure
// err_buf_size: size of error buffer
// Returns NULL on failure
MH_AudioDevice* mh_audio_open_chain(MH_PluginChain* chain, const MH_AudioConfig* config,
                                     char* err_buf, size_t err_buf_size);

// Close the audio device
// Automatically stops playback if running
void mh_audio_close(MH_AudioDevice* dev);

// Start audio playback
// Returns 1 on success, 0 on failure
int mh_audio_start(MH_AudioDevice* dev);

// Stop audio playback
// Returns 1 on success, 0 on failure
int mh_audio_stop(MH_AudioDevice* dev);

// Check if audio is currently playing
// Returns 1 if playing, 0 if stopped
int mh_audio_is_playing(MH_AudioDevice* dev);

// Set input callback for effect plugins
// The callback will be called from the audio thread to get input audio
// Pass NULL to clear the callback (silence input)
// Blocks until the audio thread has finished any call to the previous
// callback, so its user_data may be freed on return. Do not call from the
// callback itself.
void mh_audio_set_input_callback(MH_AudioDevice* dev, MH_AudioInputCallback cb, void* user_data);

// Get the actual sample rate (may differ from requested)
double mh_audio_get_sample_rate(MH_AudioDevice* dev);

// Get the actual buffer size in frames
int mh_audio_get_buffer_frames(MH_AudioDevice* dev);

// Get the number of output channels
int mh_audio_get_channels(MH_AudioDevice* dev);

// Connect MIDI input port (can be called while running)
// port_index: MIDI input port index (use mh_midi_enumerate_inputs to list)
// Returns 1 on success, 0 on failure
// Events are stamped on arrival and placed in the next block at the position
// they arrived within the previous callback period: one block of latency, no
// block-boundary jitter. mh_audio_send_midi events are placed the same way.
int mh_audio_connect_midi_input(MH_AudioDevice* dev, int port_index);

// Connect MIDI output port (can be called while running)
// port_index: MIDI output port index (use mh_midi_enumerate_outputs to list)
// Returns 1 on success, 0 on failure
int mh_audio_connect_midi_output(MH_AudioDevice* dev, int port_index);

// Disconnect MIDI input (can be called while running)
// Returns 1 on success, 0 on failure
int mh_audio_disconnect_midi_input(MH_AudioDevice* dev);

// Disconnect MIDI output (can be called while running)
// Returns 1 on success, 0 on failure
int mh_audio_disconnect_midi_output(MH_AudioDevice* dev);

// Get connected MIDI input port index (-1 if not connected or virtual)
int mh_audio_get_midi_input_port(MH_AudioDevice* dev);

// Get connected MIDI output port index (-1 if not connected or virtual)
int mh_audio_get_midi_output_port(MH_AudioDevice* dev);

// MIDI output events the audio callback could not queue because the pump
// was behind and the ring was full. Monotonic for the device's lifetime;
// non-zero means generated MIDI was lost.
long mh_audio_get_midi_out_dropped(MH_AudioDevice* dev);

// Create a virtual MIDI input port (can be called while running)
// Other applications can send MIDI to this port
// Disconnects any existing MIDI input connection
// Returns 1 on success, 0 on failure (or if platform doesn't support virtual ports)
int mh_audio_create_virtual_midi_input(MH_AudioDevice* dev, const char* port_name);

// Create a virtual MIDI output port (can be called while running)
// Other applications can receive MIDI from this port
// Disconnects any existing MIDI output connection
// Returns 1 on success, 0 on failure (or if platform doesn't support virtual ports)
int mh_audio_create_virtual_midi_output(MH_AudioDevice* dev, const char* port_name);

// Reason for the last failed MIDI connect or virtual-port create, including
// the one attempted by mh_audio_open. "" after a success. Valid until the next
// such call on this device.
const char* mh_audio_get_midi_error(MH_AudioDevice* dev);

// Check if MIDI input is a virtual port
// Returns 1 if virtual, 0 if physical port or not connected
int mh_audio_is_midi_input_virtual(MH_AudioDevice* dev);

// Check if MIDI output is a virtual port
// Returns 1 if virtual, 0 if physical port or not connected
int mh_audio_is_midi_output_virtual(MH_AudioDevice* dev);

// Send MIDI event to the plugin (thread-safe, can be called while playing)
// Events are queued and processed at the start of the next audio buffer
// status: MIDI status byte (e.g., 0x90 for note on, 0x80 for note off)
// data1: first data byte (e.g., note number)
// data2: second data byte (e.g., velocity)
// Returns 1 on success, 0 on failure (e.g., queue full)
// Queue a MIDI event for the plugin from application code.
//
// Call from a single thread. The event goes onto a lock-free
// single-producer/single-consumer ring that is separate from the one the MIDI
// input port feeds -- sharing that ring made the input thread and this function
// two producers on an SPSC structure, corrupting its indices and losing or
// duplicating events. Returns 1 if queued, 0 if the ring is full.
int mh_audio_send_midi(MH_AudioDevice* dev, unsigned char status, unsigned char data1, unsigned char data2);

// Queue a SysEx message for the plugin: the complete message, 0xF0 through
// 0xF7. Same single-thread rule as mh_audio_send_midi, but a ring of its own,
// so the two may be called from different threads. Returns 1 if queued, 0
// if the message is malformed or the ring is full.
int mh_audio_send_sysex(MH_AudioDevice* dev, const unsigned char* data, int len);

// ---------------------------------------------------------------------------
// Host playhead
// ---------------------------------------------------------------------------
//
// Until this existed the live device had no transport at all: it never called
// mh_set_transport, so a tempo-synced delay, an arpeggiator or an LFO running
// under mh_audio_* saw no host tempo and a playhead pinned at sample 0.
// Offline renders had one; realtime did not.
//
// The audio thread owns the transport and is its only writer. These setters
// post commands to a lock-free ring which it drains at the top of each block,
// so a change never tears and never blocks the caller. That also means a
// setter's effect is visible one block later, which for tempo and playback
// state is inaudible and for correctness is the point.
//
// Call the setters from a single thread (they share one producer ring).
// Transport is off by default: a device that does not enable it behaves
// exactly as before, passing no playhead to the plugin.

// Enable or disable the host playhead. When disabled the plugin is told there
// is no transport, which is what it saw before this existed.
// Returns 1 on success, 0 on failure.
int mh_audio_set_transport_enabled(MH_AudioDevice* dev, int enabled);

// Is the host playhead enabled? Returns 1 or 0.
int mh_audio_get_transport_enabled(MH_AudioDevice* dev);

// Start and stop the playhead. Stopping holds the position; use
// mh_audio_transport_set_position to rewind.
int mh_audio_transport_play(MH_AudioDevice* dev);
int mh_audio_transport_stop(MH_AudioDevice* dev);

// Tempo in beats per minute. Must be > 0.
int mh_audio_transport_set_bpm(MH_AudioDevice* dev, double bpm);

// Time signature. Both must be > 0.
int mh_audio_transport_set_time_sig(MH_AudioDevice* dev, int numerator, int denominator);

// Move the playhead. Position is in samples from the start.
int mh_audio_transport_set_position(MH_AudioDevice* dev, long long position_samples);

// Loop points, in samples. enabled=0 disables looping; when enabled,
// end must be greater than start.
int mh_audio_transport_set_loop(MH_AudioDevice* dev, int enabled,
                                long long start_samples, long long end_samples);

// Recording flag. Passed to the plugin; minihost records nothing itself.
int mh_audio_transport_set_recording(MH_AudioDevice* dev, int recording);

// Read the current transport back.
//
// The audio thread publishes a snapshot each block and this copies the most
// recent one through a seqlock, so the copy is never torn. Returns 1 on
// success, 0 if transport is disabled or nothing has been published yet.
int mh_audio_get_transport(MH_AudioDevice* dev, MH_TransportInfo* out);

// Listen for OSC on a UDP port and drive parameters from it directly.
//
// Addresses recognised, with one float argument in 0..1:
//
//   /mh/param/<index>              parameter <index> of the plugin
//   /mh/<slot>/param/<index>       parameter <index> of chain slot <slot>
//   /mh/<name>/param/<index>       parameter <index> of the slot called <name>
//
// Anything else is ignored. Parameters are addressed only by index: resolving
// a parameter *name* means a table of every parameter and the plugin's own
// lock, and the socket thread must have neither. Name-addressed parameters
// belong in the mapping layer above this, which resolves at bind time and
// sends numerically.
//
// Slot names are the exception, and are worth the small table: see
// mh_audio_set_slot_name for why a position is not a durable address.
//
// The value goes straight onto the control parameter ring, so the socket
// thread never blocks and never takes the GIL -- which is the advantage of
// this over receiving in Python and calling mh_audio_send_param_control. A
// Python callback pays a GIL acquisition per message.
//
// port: the UDP port to bind, or 0 to let the OS choose one (see
//   mh_audio_get_osc_port). Disconnects any existing OSC connection first.
// Returns 1 on success, 0 on failure (port in use, or not permitted).
int mh_audio_connect_osc(MH_AudioDevice* dev, int port);

// Give a chain slot a stable name for OSC addressing.
//
// The numeric form above addresses a slot by its position in the chain, which
// is only stable while the chain is built the same way. A layout generated for
// `[synth, reverb, limiter]` and saved to a file keeps working only until the
// script that builds the chain is edited -- swap two entries and every address
// silently points at a different plugin, with nothing to say so. Chains cannot
// be reordered at runtime today, so this is a hazard of the persisted layout
// outliving the code that built the chain, not of live editing.
//
// A name attached by the caller fixes that, because the caller attaches it to
// the plugin it means rather than to a position:
//
//   mh_audio_set_slot_name(dev, 1, "reverb");
//   ...  /mh/reverb/param/7  now reaches slot 1 wherever slot 1 ends up
//
// name: alphanumeric, starting with a letter, at most 63 characters -- the
//   subset that is safe in an OSC address and cannot be mistaken for the
//   numeric form. Pass NULL to clear the name.
//
// Must be called before mh_audio_connect_osc: the table is read by the OSC
// socket thread and is not written while that thread exists, which is what
// makes it lock-free rather than merely usually-fine. Returns 0 if OSC is
// already connected, if the slot is out of range, if the name is not
// acceptable, or if another slot already has it.
int mh_audio_set_slot_name(MH_AudioDevice* dev, int slot_index, const char* name);

// The name given to a slot, or NULL if it has none.
const char* mh_audio_get_slot_name(MH_AudioDevice* dev, int slot_index);

// Stop listening for OSC. Returns 1 on success, 0 if nothing was connected.
// Blocks until the socket thread has stopped.
int mh_audio_disconnect_osc(MH_AudioDevice* dev);

// The UDP port OSC is bound to, or -1 if not connected.
int mh_audio_get_osc_port(MH_AudioDevice* dev);

// Queue a parameter change for the plugin from application code.
//
// Call from a single thread, exactly as mh_audio_send_midi requires and for
// the same reason: the change goes onto a lock-free single-producer ring, and
// a second concurrent producer would corrupt its indices. A control surface
// driving parameters from its own thread uses mh_audio_send_param_control
// instead, which has a ring of its own.
//
// plugin_index selects the chain slot on a device opened with
// mh_audio_open_chain; pass 0 on a device opened with mh_audio_open, where any
// other value is discarded.
//
// value is normalized 0..1 and clamped when applied, matching mh_set_param.
//
// The change is applied by the audio thread at the start of the next block,
// through the _auto process entry point, rather than by writing the parameter
// underneath a running processBlock. Returns 1 if queued, 0 if the ring is
// full.
int mh_audio_send_param(MH_AudioDevice* dev, int plugin_index, int param_index, float value);

// Queue a parameter change from a control-surface thread.
//
// Identical to mh_audio_send_param but writes the ring reserved for control
// input -- a MIDI input callback, or an OSC socket thread -- so that a surface
// and application code are not two producers on one ring. Call from a single
// thread.
int mh_audio_send_param_control(MH_AudioDevice* dev, int plugin_index, int param_index, float value);

// Enable ring-buffer-based audio input for effect processing.
// Creates an internal ring buffer and installs an input callback that reads from it.
// Call mh_audio_write_input() from any thread to push audio data.
// capacity_frames: ring buffer capacity in frames (rounded up to power of 2)
// Returns 1 on success, 0 on failure.
int mh_audio_enable_input(MH_AudioDevice* dev, int capacity_frames);

// Disable ring-buffer-based audio input and revert to silence.
void mh_audio_disable_input(MH_AudioDevice* dev);

// Write interleaved audio frames into the input ring buffer (thread-safe).
// data: interleaved float audio [frame0_ch0, frame0_ch1, ..., frame1_ch0, ...]
// nframes: number of frames to write
// Returns number of frames actually written (may be less if buffer is full).
int mh_audio_write_input(MH_AudioDevice* dev, const float* data, int nframes);

// Get number of frames available in the input ring buffer for reading.
// Returns 0 if input ring buffer is not enabled.
int mh_audio_input_available(MH_AudioDevice* dev);

#ifdef __cplusplus
}
#endif
