# New node kinds

Status: implemented 2026-12-02 (C ABI 2.12.0). Where the build differs
from the proposal, the sections below say what was built.

Six node kinds and one option on an existing kind. Each fills a gap a
plugin cannot fill, or one that costs a third-party tool today:

| Kind | Layer | Gap |
|-|-|-|
| `delay` | C graph (`MH_NODE_DELAY`) | Feedback loops; fixed time offsets |
| `test_signal` | C graph (`MH_NODE_SIGNAL`) | Audio source without a file |
| `midi_channel_map` | C graph (new `MH_MidiOp`) | Remap MIDI channels |
| `midi_cc_map` | C graph (new `MH_MidiOp`) | Renumber and rescale a CC |
| `scope` | Desktop, live-only | See a waveform in the graph |
| `midi_monitor` | Desktop, live-only | See MIDI events at a point in the graph |
| `device_output.protect` | Desktop, live-only option | Mute non-finite output, clip to +-1 |

Rejected as built-ins: EQ, dynamics, reverb, pan and width. A plugin
does each of them. A built-in copy adds a parity burden and offers nothing
new. LFO or modulation into plugin parameters is also out: it needs a
parameter edge type, and `EdgeKind` has only `Audio` and `Midi`. Revisit
once automation can be drawn or recorded in the app (`TODO.md`).

## Shared decisions

- **Offline-capable kinds live in the C graph.** `delay`, `test_signal`
  and the two MIDI ops are implemented once in `minihost_graph_v2.cpp`.
  `project.py` and the desktop `project.cpp` only parse JSON and call the
  C API. This gives desktop/Python parity by construction. Generating
  the signal in each loader and feeding it through an `input` node was
  rejected: that means two implementations of the same DSP, plus a parity
  test to keep them equal.
- **Live-only kinds compile to existing C kinds.** `scope` compiles to an
  `output` node and `midi_monitor` to a `midi_output` node, the same way
  `meter` and `device_output` already work. `LiveEngine` reads their
  buffers. Offline they are discarded, as `_LiveOnlyAudioNode` in
  `project.py` already does for `meter`.
- **One registry entry each.** Every kind is one `NodeKindEntry` in
  `node_registry.cpp` plus one spec struct in `project.h`
  (`node_registry.h`).
- **ABI.** New `mh_graph_add_*` functions and new enum values are a minor
  bump (2.11 -> 2.12). The MIDI ops need care; see
  [MIDI ops](#midi_channel_map-and-midi_cc_map).

## `delay`

Delays audio by a fixed number of samples. A delay at least one block
long may close a cycle, which makes feedback possible
(`desktop_app_todo.md`: "Feedback loops").

```json
{"id": "echo", "kind": "delay", "channels": 2, "samples": 24000}
```

Decisions:

- **Length in samples, not milliseconds.** The C graph runs samples, so
  the file states exactly what runs and both loaders need no rounding
  rule. Cost: changing the project sample rate changes the delay time.
  The canvas and properties panel show milliseconds next to the value.
- **The block-length rule decides back-edges, with no flag.** If
  `samples >= max_block_size`, the delay's input edge does not count in
  the Kahn indegree at compile. The node is scheduled as a source: it
  reads its ring at the start of the block. A post-pass at the end of
  `render_block` writes its input into the ring. A shorter delay is an
  ordinary node, and its input edge orders the schedule. Rejected: a
  `feedback: true` field. It would be redundant with the length and could
  contradict it.
- **Cycle error names the fix.** If a cycle has no qualifying delay,
  compile fails with `graph contains a cycle; a feedback loop needs a
  delay of at least <max_block_size> samples`. It used to fail with
  only `graph contains a cycle`.
- **Not reported as latency.** The node adds 0 to `node_latency`. If it
  reported `samples`, fan-in compensation would delay the parallel dry
  path by the same amount and cancel the effect. The delay is
  intentional, not plugin latency.
- **Per-node ring, sized at compile.** `samples` is at most
  `MH_GRAPH_MAX_DELAY_SAMPLES` (2^20, 21.8 s at 48 kHz). Ring length is
  `nextPow2(samples + max_block_size)`, so at most 8 MiB per channel. The
  `kMaxCompensation` rings are fixed at 2^15 samples, which allows only
  0.68 s at 48 kHz, too short for an echo. The ring lives on the node:
  `DelayLine` holds a source reference the delay node does not need.
- **Feedback safety at the write.** On write, a non-finite sample becomes
  0. So does a sample with magnitude below 1e-30. A non-finite sample
  would otherwise circulate in the loop forever. A decaying loop would
  otherwise reach denormals: no code under `projects/` sets FTZ or uses
  `ScopedNoDenormals`, so denormals stay slow. Loop gain is the user's
  job, set with a `mix` gain below 1. `protect` limits the damage when it
  is wrong.
- **`samples` is topology.** A change goes through
  `liveTopologyFingerprint` and restarts Live. A live
  `mh_graph_set_delay_samples` waits until someone needs to sweep delay
  time in Live. It cannot cross the back-edge threshold without a
  recompile.

C ABI:

```c
MH_NodeId mh_graph_add_delay(MH_PluginGraph* g, int channels, int samples,
                             char* err_buf, size_t err_buf_size);
```

Out of scope: a MIDI delay. Audio fan-in compensation already covers
instrument latency, because a MIDI-driven instrument is a plugin node
with a latency. MIDI that leaves through `midi_output` to external gear
is the only uncompensated path. Add a MIDI delay when someone needs it.

## `test_signal`

An audio source with no input port.

```json
{"id": "sweep", "kind": "test_signal", "channels": 2,
 "type": "sweep", "level_db": -6.0,
 "f0": 20.0, "f1": 20000.0, "length_seconds": 10.0,
 "repeat_seconds": 0}
```

Defaults: `type` `sine`, `level_db` -12, `freq` 1000, `f0` 20, `f1`
20000, `length_seconds` 10, `repeat_seconds` 0, `seed` 1. Frequencies must
lie in (0, sample_rate / 2]; `level_db` must be <= 0.

| `type` | Fields | Output |
|-|-|-|
| `sine` | `freq` | Sine at `level_db` |
| `noise` | `seed` | White noise, uniform in +-level |
| `sweep` | `f0`, `f1`, `length_seconds` | Exponential sine sweep, then silence |
| `impulse` | none | One sample at `level_db`, then silence |

Decisions:

- **Time origin is the frame count since compile.** Offline it starts at
  frame 0. In Live it starts when the engine starts or restarts. Tying it
  to transport Play was rejected: the C graph has no transport, and
  offline renders have no Play.
- **`repeat_seconds` (0 = once).** In Live, a one-shot impulse or sweep
  fires before anyone listens. Repeating also gives periodic impulses for
  watching a reverb or delay tail. It restarts every type: a sine restarts
  its phase, noise its sequence.
- **Noise PRNG is specified.** xorshift32 seeded with `seed` (0 maps to 1,
  range [0, 2^32 - 1]). It lives in C, so both renderers produce the same
  samples.
- **All channels are identical.** Decorrelated stereo noise is the
  alternative. Add it as `type: "noise_decorrelated"` if a width test
  needs it.
- **Render length.** A project whose only sources are `test_signal` nodes
  must set `duration_seconds`. The existing "no input nodes and no
  duration_seconds" error in both loaders covers this unchanged.

C ABI: `mh_graph_add_signal(g, channels, const MH_SignalParams*, ...)`.
The struct is passed by pointer, not by value, so the problem in the next
section does not arise. It has no `struct_size` member: no other minihost
struct has one, and a new field can come with a new entry point, as the
MIDI ops plan does.

Sample computation is in `double` and converted to `float` on output.
The parity test compares the desktop render with the Python render, not
a formula.

## `midi_channel_map` and `midi_cc_map`

```json
{"id": "split", "kind": "midi_channel_map", "map": [0, 0, 2, -1, ...]}
{"id": "modwheel", "kind": "midi_cc_map",
 "src_cc": 1, "dst_cc": 74, "out_min": 127, "out_max": 0}
```

- `midi_channel_map`: `map` holds 16 entries. Entry `i` is the output
  channel for input channel `i`, or -1 to drop the event. Applies to
  channel-voice messages. System messages pass through unchanged, as in
  `MH_MIDI_OP_FILTER`. `midi_filter` can only mask channels, so this map
  is what lets one controller drive a multitimbral instrument.
- `midi_cc_map`: a CC `src_cc` becomes `dst_cc`, with its value scaled
  linearly from 0..127 to `out_min..out_max`. If `out_min > out_max`, the
  range is inverted. Other events pass through. One mapping per node;
  chain nodes for more. A table of mappings in one node was rejected
  until a project needs more than two.

**ABI decision.** `MH_MidiProcessorParams` is passed by value
(`mh_graph_add_midi_processor`, `mh_graph_set_midi_processor_params`).
The header's minor-bump rule ("new fields appended to existing structs",
`minihost.h`) holds only for structs passed by pointer. Appending fields
to a by-value struct changes how the struct is passed, so a binary built
against 2.11 would pass the wrong layout. Two options:

1. **Chosen:** add `mh_graph_add_midi_processor_ex` and
   `mh_graph_set_midi_processor_params_ex`. Both take
   `const MH_MidiProcessorParamsEx*`: the old struct as `base`, then
   `channel_map[16]`, `src_cc`, `dst_cc`, `out_min`, `out_max`. No
   `struct_size`, as for `MH_SignalParams`. The old functions stay,
   forward to the `_ex` ones, and reject the new ops. This is a minor
   bump.
2. Rejected: append to the existing struct and bump the major version.
   That breaks every compiled caller for two fields.

Both ops are stateless per event, so `MH_NODE_MIDI_PROCESSOR` scheduling
does not change. `_core.cpp` `parse_processor_params` switches to the
`_ex` struct for all ops. CC values round to nearest:
`out_min + (out_max - out_min) * v / 127`. A new `midi_cc_map` maps CC 1
to CC 1, a no-op until edited.

## `scope`

A live-only audio sink. It draws a waveform in its canvas node box,
the same way `meter` draws in `paintMeter`.

```json
{"id": "look", "kind": "scope", "channels": 2, "window_ms": 50}
```

- **Data path.** The audio thread decimates each channel to min/max pairs
  per `window_ms / 128` span. It writes them to a `juce::AbstractFifo`
  ring per scope. The canvas timer that already calls `feedMeter` drains
  the ring. The audio thread does not lock or allocate.
- **Offline.** Discarded, like `meter` (`_LiveOnlyAudioNode` in
  `project.py`).
- **A visual node.** The registry gives `scope` a default size of
  320x180 px (`NodeKindEntry::visual_size`), and the user can resize it
  from the bottom-right corner. The size is saved in `layout` as `w` and
  `h`. Double-click opens the same view in a resizable window. A first
  version used a 64 px box, which left about 134x23 px for the waveform.
  Bins are drawn as vertical min/max bars, newest on the right.
- **Spectrum view deferred.** It needs an FFT. `juce_dsp` is not linked
  today (no hit in either `CMakeLists.txt`). It would be added as a
  `view: "spectrum"` field once the waveform view has been used.

## `midi_monitor`

A live-only MIDI sink. The node box shows the latest event and a count.
Double-click opens a window that lists the last 256 events with
channel, type, data and block time.

```json
{"id": "mon", "kind": "midi_monitor"}
```

- Compiles to `MH_NODE_MIDI_OUTPUT`. `LiveEngine` reads it with
  `mh_graph_get_midi_output_events` and pushes into an `AbstractFifo`.
- Offline: discarded. `project.py` loads it as a `midi_output` with no
  sink, which already drains and discards.
- Event times are transport positions (`chunk_pos` plus the event's
  offset), so a take starts at 0 s.
- It can be a MIDI fan-out target next to a plugin, so monitoring
  changes no other routing.

## `device_output.protect`

Not a new node. It is a boolean on `device_output`, default `true`.

```json
{"id": "spk", "kind": "device_output", "channels": 2, "protect": true}
```

Behaviour, applied in `live.cpp` when copying to the device:

- A protected node whose chunk has any non-finite sample is left out of
  the device sum for that chunk, and a counter rises. The status bar
  shows the count, next to the sample-rate mismatch warning.
- If any `device_output` is protected, each device channel's sum is
  clipped to +-1. Clipping each node first would let two nodes sum to 2.
- A project with no `device_output` sends output 0 to the speakers (the
  legacy path). That path is not protected: it has no node to hold the
  option.

Decisions:

- **An option, not a node.** A separate node can be left out of the
  graph. The danger it guards against (a feedback loop or a plugin
  producing NaN) shows up in Live only, at the device.
- **Live only.** Offline files stay faithful to the graph. A file can
  hold NaN or values over 1 without harming anyone. `project.py` ignores
  the field.
- **No DC blocker.** It adds a filter with state and phase shift to every
  live output. Clipping already bounds speaker excursion. Add it if DC
  turns up in practice.

## Tests

Use the existing patterns:

| Kind | Test |
|-|-|
| `delay` | C-level: impulse in, impulse out at `samples`. A cycle without a delay is rejected with the new message. Parity: a feedback loop rendered by desktop and Python, max diff 0 (`test_desktop_render_parity.py`). Non-finite input becomes 0 in the loop. |
| `test_signal` | Parity for each `type`. Impulse position and `repeat_seconds` period. Same noise for the same seed. |
| MIDI ops | `tests/test_graph_v2_midi_maps.py`: each op, bad params, switching op with `set_params`. The old ops go through the plain function, which now forwards to `_ex`; the existing MIDI tests cover it. Live and Python through `midi_output` (`tests/test_desktop_live_views.py`). |
| `scope`, `midi_monitor` | `--live-selftest` writes the queued bins and events to `.scope.txt` and `.monitor.txt`. Python renders a project holding them. The scope's drawing is checked in a `--canvas-script` snapshot (`tests/test_desktop_canvas.py`). The monitor's node text and window are untested. |
| `protect` | `--live-selftest`: a sine at gain 3 reaches the device at exactly +-1; with `protect: false` it does not; an infinite gain mutes every chunk and is counted. Save keeps `protect: false` and omits the default. |

## Order

Proposed: `protect`, `delay`, `test_signal`, MIDI ops, `midi_monitor`,
`scope`. Built: `delay` and `test_signal` first, then the rest in the
proposed order.

## Open questions

- Should `render_block` set FTZ/DAZ for the whole graph, instead of
  `delay` flushing on write? That would change plugin behaviour, which
  is why this note keeps the flush local.
- `chains.md` lists macro parameters as planned. Should `midi_cc_map`
  wait for them, so a CC can target a macro rather than a CC?
