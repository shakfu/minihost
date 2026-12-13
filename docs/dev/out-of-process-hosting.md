# Out-of-process plugin hosting

Status: design sketch, not implemented. Nothing here is measured. Claims
marked *(unverified)* need a prototype before they are relied on.

Out-of-process hosting runs a plugin in a child process. The host exchanges
audio, MIDI and control messages with the child over inter-process
communication (IPC).

It stays gated on evidence, per the
[crash-resilience decision](desktop_app.md#crash-resilience-decided). This
document records what the work would be, so the decision can be costed.

## Goals

- A plugin crash or hang ends one child, not the host.
- Plugins load concurrently. Today every load runs on the one plugin thread
  (`runOnMsg` in `minihost.cpp`).
- `PluginChain`, `mh_graph`, the Python bindings and the desktop app keep
  working against the same `MH_Plugin*`.

Non-goals:

- Security sandboxing. The child runs with the user's full privileges.
- Making isolation the default. In-process stays the default.
- Bit-exact timing parity in realtime. Offline output must be bit-identical.

## Three places to put the process boundary

| | A. Per render job | B. Per graph | C. Per plugin |
|-|-|-|-|
| Child runs | a whole CLI or `render_project` call | one `mh_graph` engine | one `MH_Plugin` |
| New C code | none | graph ABI proxy | plugin ABI proxy |
| Crash costs | one job | the running graph | one node |
| Names the crashed plugin | no | with a breadcrumb in shared memory | yes |
| IPC round trips per block | 0 | 1 | 1 per isolated plugin |
| Parallel loading | across jobs | across graphs | yes |
| Works in realtime | n/a | yes | yes |

Recommendation: A first, then C. Skip B.

- A needs no library change. A batch runner starts one process per file and
  records `crash` or `timeout` per job, as `plugincache.py` already does for
  scans. It covers "one bad plugin must not end a 500-file batch".
- C is the only option that gives parallel loading and per-node recovery.
  Its wire protocol is the existing C API, which is already flat C structs.
- B costs one round trip per block regardless of graph size, which is its
  one advantage. It is rejected because a crash still stops all audio, and
  `mh_graph`'s ABI (shared buffers, staged automation, meters) is wider and
  changes more often than the plugin ABI.

The rest of this document describes C.

## Architecture

```text
host process                               child process (one per plugin)
------------                               ------------------------------
MH_Plugin (remote)                         MH_Plugin (real, today's code)
  control: request/reply  <--- pipe --->     main thread = plugin thread
  audio:   block header   <--- shm  --->     audio thread: waits, calls
           + channel data                    mh_process_*, signals back
           + MIDI in/out
  wake:    2 semaphores   <------------>
```

- **Proxy at the C API, not at `juce::AudioPluginInstance`.** `MH_Plugin`
  gains a `remote` member. Each `mh_*` function forwards when it is set.
  The child calls the same `mh_*` function on a real `MH_Plugin`. A proxy
  `AudioPluginInstance` subclass would leave `minihost.cpp` untouched, but
  it must reimplement parameters, buses, programs and the playhead as live
  JUCE objects. The C structs (`MH_Info`, `MH_ParamInfo`, `MH_MidiEvent`,
  `MH_TransportInfo`, `MH_ParamChange`) copy onto the wire as they are.
- **One child per plugin.** Per-vendor or per-format grouping uses less
  memory but one crash then ends several nodes. Add grouping only if child
  count becomes a measured problem.
- **The child is the existing worker pattern.** Add
  `mh_plugin_host_worker_main(argc, argv)` and a `--mh-host-one` flag
  beside `mh_plugin_scan_worker_main` and `MH_SCAN_WORKER_FLAG`. Python
  spawns `python -m minihost._host_worker`, as it does `_scan_worker`.
- **The child's main thread is its plugin thread.** Thread-affine calls
  need no marshaling inside the child beyond what `runOnMsg` does today.

### Control channel

Use `juce::ChildProcessCoordinator` and `juce::ChildProcessWorker`
(`juce_events/interprocess/juce_ConnectedChildProcess.h`). They give
bidirectional messages and detect a dead peer by ping timeout. The desktop
scanner already uses them (`projects/minihost_desktop/src/plugin_scanner.cpp`).
Whether they link in the headless build is *(unverified)*.

- Messages: `u32 request_id, u16 opcode, payload`. The opcode is one per
  forwarded `mh_*` function.
- Replies carry the return value and out-parameters. State chunks
  (`mh_get_state`, `mh_get_program_state`) travel here as byte blobs.
- The child sends unsolicited events for the callbacks set with
  `mh_set_change_callback`, `mh_set_param_value_callback` and
  `mh_set_param_gesture_callback`. The host replays them on its own
  callback path.
- Every request has a deadline. On expiry the host kills the child and
  marks the plugin dead.
- The protocol carries `mh_api_version`. Host and child must match exactly;
  both ship in the same build.

### Audio channel

One shared-memory region per plugin, sized at open from `max_block_size`
and the bus layout:

```text
header   seq, opcode (process | midi_io | auto | sidechain | double),
         nframes, counts, MH_TransportInfo, result, midi_out_dropped,
         latency_samples
inputs   main + sidechain channels, planar
outputs  planar
midi     MH_MidiEvent in[], out[]
auto     MH_ParamChange[]
```

- `juce::MemoryMappedFile` in `readWrite` mode maps with `MAP_SHARED` on
  POSIX (`juce_SharedCode_posix.h:589`). Both processes map one temp file.
  On Linux place it under `/dev/shm`. Windows behaviour is *(unverified)*.
- The host copies inputs in, signals, waits, and copies outputs out. This
  adds two copies per block to the one `processBuf` copy made today.
- The exchange is synchronous, so it adds no latency.
  `mh_get_latency_samples_rt` reads the value the child wrote to the header.
- An asynchronous exchange (child runs one block behind) removes the wait
  from the audio thread. It is rejected for v1: it adds `max_block_size`
  samples of latency per isolated plugin.
- `mh_set_param_rt` cannot use the pipe. Queue the change into the next
  block's `auto` array at offset 0.

### Waking the peer

Two cross-process semaphores per plugin: host-to-child and child-to-host.

- The host audio thread waits with a deadline. Offline: seconds. Realtime:
  a multiple of the block duration.
- On expiry it zeroes the outputs, returns 0 and marks the plugin dead. It
  never waits without a bound.
- Candidate primitives: `sem_open` named semaphores on macOS and Linux, an
  Event object on Windows. A futex on a word inside the shared region
  avoids a syscall when the peer is already done; macOS exposes one only
  from 14.4 (`os_sync_wait_on_address`) *(unverified)*.
- The child's audio thread needs realtime priority. On macOS the host's
  device thread belongs to an audio workgroup. Whether a thread in another
  process can join it is the main open question for realtime use.

## Failure handling

A plugin is *dead* once its child exits, a control deadline expires, or an
audio wait expires.

- `mh_process*` on a dead plugin writes silence and returns 0.
- Every other call fails. Add `mh_get_exit_status` so the caller can report
  `crash` (with the signal) or `timeout`, the two statuses the scan cache
  already uses.
- The change callback fires once with a new "process exited" flag.
- `mh_graph` and `PluginChain` already handle a failing `mh_process*`
  return; they need no new path *(unverified for the Live engine)*.
- Restart is the caller's job in v1: close, reopen, `mh_set_state` with
  the last chunk it saved. An automatic restart needs a policy for how
  often the host snapshots state, and `mh_get_state` can be slow.

## API

One new open path. Everything else keeps its signature.

```c
/* Like mh_open_ex, but the plugin runs in a child process.
   worker_argv follows mh_plugin_cache_scan_supervised: NULL uses this
   executable, which must call mh_plugin_host_worker_main in main(). */
MH_Plugin* mh_open_isolated(const char* plugin_path, double sample_rate,
                            int max_block_size, int main_in_ch,
                            int main_out_ch, int sidechain_in_ch,
                            const char* const* worker_argv, int worker_argc,
                            char* err_buf, size_t err_buf_size);
```

```python
plugin = minihost.Plugin(path, sample_rate=48000, isolated=True)
```

- `mh_get_juce_processor` returns NULL for an isolated plugin.
- `mh_open_async` on isolated plugins loads in parallel, which closes the
  "truly parallel loading" item in `TODO.md`.
- This is an additive C ABI change (minor version bump).

## Editors

A plugin editor must live in the process that owns the instance, so the
child opens the window.

- The child must be a GUI process. That conflicts with the headless
  default; the desktop app would ship a second, non-headless worker.
- The desktop plugin window adds host controls (program selector, bypass,
  `.vstpreset` load and save). They would move into the child's window or
  be driven over the control channel.
- Window ordering, focus and keyboard shortcuts across two processes are
  platform-specific. This is the largest unknown in the desktop work.

Headless library and Python users are unaffected: they have no editors.

## Phases

0. **Measure.** A 200-line prototype: two processes, one shared region, two
   semaphores, a sine copied through. Record round-trip time and its worst
   case at 64, 256 and 1024 frames on macOS, Linux and Windows, idle and
   under CPU load. Stop here if the worst case exceeds a set fraction of
   the block at 256 frames.
1. **Per-job isolation (A).** A batch runner in Python around the existing
   CLI. No C change.
2. **Isolated plugin, offline.** Control channel, shared region, blocking
   waits with long deadlines. Delivers crash containment and parallel
   loading to the library and Python.
3. **Realtime.** Short deadlines, child thread priority, dead-plugin
   handling in the desktop Live engine.
4. **Editors.** GUI worker for the desktop app.

Phases 2 and 3 are separable. Phase 2 alone is useful to Python users and
carries none of the realtime risk.

## Testing

- Extend `MinihostTestFx` with parameters that abort, spin forever, or
  corrupt the heap: on load, in `processBlock`, and in `getStateInformation`.
  `TODO.md` already asks for a fixture extension.
- Offline output of an isolated plugin is bit-identical to in-process, for
  every `process*` variant.
- A crash or hang in each of the three places leaves the host running and
  reports the right exit status.
- Run the existing `Plugin` suite a second time with `isolated=True`.
- Killing the host leaves no orphan child and no leaked shared region.

## Open questions

- Does phase 0 show a worst-case round trip that realtime use can accept?
- Can the child's audio thread join the host's audio workgroup on macOS?
- Does a child with no window need `LSUIElement` or an activation policy
  to stay out of the Dock while still running a CFRunLoop
  (`minihost_pump_mac.cpp`)?
- AudioUnit and CLAP in a child: any format that assumes it shares a
  process with its host?
- Memory per child. Each one loads JUCE and the plugin; the cost at 50
  plugins decides whether grouping is needed.
- Double precision: one region layout for `float` and `double`, or two?
