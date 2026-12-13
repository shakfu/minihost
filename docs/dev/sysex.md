# SysEx support

Status: implemented in C ABI 2.13.0 (minihost 0.14.0). User-facing API: `docs/api_c.md`
(System Exclusive) and `docs/api_python.md`. This file records the design
decisions and the limits.

A System Exclusive (SysEx) message is a MIDI message of arbitrary length,
framed by `0xF0` and `0xF7`. `MH_MidiEvent` holds a status byte and two data
bytes.

## Before 2.13.0

| Where | Behaviour |
|-|-|
| Plugin output | Emitted as a 3-byte event `F0 d1 d2`; a chain fed it to the next plugin |
| `mh_midi_file_load` | Each SysEx became the same truncated event |
| Plugin input | A `0xF0` event became a malformed 3-byte `juce::MidiMessage` |
| Device input | libremidi's `ignore_sysex` defaults to true, so nothing arrived |
| `minihost midi` CLI forwarding | Forwarded the first 3 bytes |
| Python MIDI files, desktop project loader | Dropped |

The plugin formats already carried SysEx once it was in the
`juce::MidiBuffer`; see Plugin formats below.

MPE configuration does not need SysEx: the MPE Configuration Message is
RPN 6, sent as control changes.

## Decisions, with the alternative each one rejected

- **`MH_MidiEvent` keeps its layout.** A SysEx event has status `0xF0` and
  `data1 | data2 << 8` indexes an `MH_SysExPool`. It keeps its place among
  short messages at the same offset. A variable-length event struct was
  rejected: it breaks every caller, the chain's 4096-event stage, the
  graph's per-node buffers and the device ring. A separate SysEx list was
  rejected: it loses the order between a SysEx message and the short
  messages around it.
- **One pool per block, shared by every plugin in a container.** Events are
  copied between chain stages and graph nodes unchanged, and graph MIDI
  processors and merges pass `0xF0` events through without code changes. A
  pool per stream would need bytes moved and indices rewritten at each copy.
- **The pool is a per-call argument.** Plugins, chains and buses have
  `_pool` variants of their MIDI process functions, which every container
  and the audio device call. Setters that attach a pool to a plugin, chain
  or bus were rejected: a plugin would keep a pointer to a pool its caller
  had freed, and re-attaching per call from a container would leave a
  closed chain's plugins pointing at its freed pool. The graph is the
  exception (`mh_graph_set_sysex_pool`): its input is staged by separate
  calls before `mh_graph_render_block`, so the pool must last across them.
- **Fixed capacity, drop and count.** A pool never allocates after
  creation, so it is safe on the audio thread. A message that does not fit
  is dropped and counted by `mh_get_sysex_dropped`; chains and graphs add
  that count to their MIDI-dropped counters.
- **Without a pool, SysEx is dropped.** Callers that never attach one stop
  receiving the truncated event.

## Python binding

Each `Plugin`, `PluginChain`, `PluginBus` and `PluginGraph` owns a pool
(`SysExBuffer` in `_core.cpp`) and passes it to each native call. The
graph's is attached only for `render_block`.

- Input always fits: on the Python thread the pool grows, copying messages
  in order so indices stay valid.
- Output cannot grow it, so each call starts with room for the input again,
  and at least 256 messages and 64 KiB. An echoing plugin therefore fits.
- `PluginGraph` stages events across several calls before a render, so its
  pool is cleared at the first staging call or render after a render.

## Audio device

Three SPSC rings of length-prefixed records (`sysex_ringbuffer.{h,cpp}`)
sit beside the `MH_MidiEvent` rings: MIDI input thread, `send_sysex` caller,
and audio thread to the output pump. Each callback clears a device-owned
pool (256 messages, 128 KiB), moves queued SysEx into it, and stamps each
message by arrival time like short messages.

- A message that does not fit this callback's pool stays queued for the next.
- Input events are sorted by offset, then arrival time, so a SysEx keeps its
  place among short messages from other rings.
- For output, the audio thread pushes the SysEx record, then an
  `MH_MIDI_SYSEX` event into the short-message ring as a marker. The pump
  sends the record when it reaches the marker, so order is kept. Room for
  the marker is checked first (`mh_midi_ringbuffer_can_push`), so no record
  is queued without one.
- `mh_audio_send_midi` refuses status `0xF0`, which would be read as a pool
  index.

## Desktop app

`readMidiFileEvents` keeps file SysEx in a side table per MIDI input.
`LoadedProject` owns a pool attached to the graph. The offline renderer and
`LiveEngine` clear it per block and copy the block's file messages into it
(`LoadedProject::stageSysEx`).

Live MIDI input uses the marker scheme of the audio device's output: the
MIDI thread pushes the record into a SysEx ring, then a marker into the
event ring. The audio thread copies each record into a pool cleared per
callback, and per chunk into the graph's pool (`stageLiveSysEx_`). Discarding
the event ring at `start()` also discards one record per marker.

## Plugin formats

From the JUCE 8 headless hosting source; VST3 and CLAP are also tested.

| Format | In | Out |
|-|-|-|
| VST3 | `juce_VST3Common.h`, with offset | with offset |
| CLAP | `minihost_clap.cpp`, with offset | with offset |
| AudioUnit | `MusicDeviceSysEx`, which has no offset: at block start | reassembled by `MidiDataConcatenator`; all AU output is at offset 0 |
| LV2 | `midi:MidiEvent` atom, with offset | with offset |

LV2 atom ports hold 8192 bytes (`Ports::sequenceSize`) unless the plugin
asks for more with `rsz:minimumSize`. Events past that in one block are
lost.

## Limits

- 65535 bytes per message: JUCE's `MidiBuffer` limit.
- 65536 messages per pool: the 16-bit index.
- A message is never split across blocks. SMF `F7` escape packets
  (continuation SysEx) are skipped.
- JUCE's VST3 hosting passes at most 2048 events per block (`TODO.md`);
  whether SysEx counts toward it is unverified.
- The desktop MIDI monitor shows a SysEx event as `F0` and its pool index.

## Tests

- `tests/test_sysex.py`: byte-identical round trips through `MinihostTestFx`
  for 3 to 65535 bytes. Also covers order among short messages, automation
  splits, sidechain, chain, bus, graph through a MIDI processor, pool reuse,
  validation, CLAP and MIDI files.
- `tests/test_midi_device_loopback.py`: `send_sysex` to the device's MIDI
  output in order among short messages, and SysEx from a MIDI input port
  through the plugin.
- `tests/test_desktop_live.py`: live device SysEx reaching a `midi_output`
  in order, alone and merged with a file's events and SysEx
  (`--live-midi-in`).
- The AudioUnit round trip in `test_sysex.py` runs only when
  `MINIHOST_TEST_AU_FX` names an installed `MinihostTestFx.component`.
- `tests/native/sysex.cpp` (`make native-tests`, ASan/UBSan): pool framing,
  capacity, index encoding, ring wrap-around, and a two-thread ring run.

## Open questions

- LV2 SysEx is unverified at runtime: no fixture echoes MIDI.
