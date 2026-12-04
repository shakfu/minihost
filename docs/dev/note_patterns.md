# Note patterns and a note editor

Status: proposal, 2026-12-04. No code yet. Open questions are numbered
Q1-Q11 and collected at the end.

Goal: a `pattern` node that plays an edited list of notes in a loop, and a
grid editor for it in the desktop app. The generative `sequencer` node can
be frozen into a pattern and then edited by hand.

Out of scope: a linear timeline, clips arranged on tracks, automation
lanes, and recording. A pattern is one node in the graph. It loops and
does not know about arrangement.

## Current state

- `sequencer` generates notes from a seed: scale, density, octave range,
  `mutate`. It exists twice and the two must match bit for bit:
  - C++: `projects/minihost_desktop/src/sequencer.h` (`sequencerEvents`).
  - Python: `src/minihost/_sequencer.py` (`events`), a port.
- `tests/test_desktop_sequencer.py` checks the desktop against expected
  notes. It does not compare the two implementations directly.
- The C graph has no sequencer node and no tempo. A sequencer compiles to
  an `MH_NODE_MIDI_INPUT`. Three callers compute its events per block and
  push them with `mh_graph_set_midi_input_events`:
  - `LiveEngine` (`live.cpp`), per audio chunk, with the chunk's tempo.
  - The desktop offline renderer (`project.cpp`).
  - `project.py`, the Python offline renderer.
- `midi_input` with a `source` file plays a `.mid` in both renderers.
- `docs/dev/new_nodes.md` set the rule for offline-capable kinds: one
  implementation in C, so desktop and Python match by construction. The
  sequencer predates that rule.
- `docs/dev/desktop_app_todo.md` lists "clip editing" as a non-goal. This
  proposal needs that line changed (step 0 below).

## Step 1: one implementation of note generation

Both `sequencer` and `pattern` generate MIDI from (parameters, sample
rate, tempo, sample range). Implement each once in `libminihost`.

Two options:

| | A: pure functions | B: graph nodes |
|-|-|-|
| Shape | `mh_sequencer_events`, `mh_pattern_events` | `MH_NODE_SEQUENCER`, `MH_NODE_PATTERN` |
| Tempo | Caller passes it, as today | Graph needs tempo and position per block |
| ABI | Two functions, minor bump | `mh_graph_render_block` gains transport, or a new setter |
| Callers | Unchanged scheduling; swap the event source | Stop pushing events |
| Live edits | Existing `SequencerUpdate` path keeps working | Needs a graph-side update path |

Recommended: A. It removes the duplication without touching the graph's
render contract. The three callers already own tempo and position; B
moves that state into the graph for no other gain. Revisit B if a second
tempo-aware graph node appears (the metronome is live-only today).

Sketch:

```c
// Events at absolute samples [s0, s1), in time order. sample_offset is
// relative to s0. Returns the event count; if it exceeds capacity, only
// `capacity` events are written and the caller retries with more room.
// No allocation: safe on the audio thread.
int mh_sequencer_events(const MH_SequencerParams* p, double sample_rate,
                        double bpm, int64_t s0, int64_t s1,
                        MH_MidiEvent* out, int capacity);

typedef struct MH_PatternNote {
    double beat;            // start, in beats from the loop start
    double length;          // in beats, > 0
    unsigned char note;     // 0-127
    unsigned char velocity; // 1-127
} MH_PatternNote;

int mh_pattern_events(const MH_PatternNote* notes, int num_notes,
                      double loop_beats, int channel, double sample_rate,
                      double bpm, int64_t s0, int64_t s1,
                      MH_MidiEvent* out, int capacity);
```

Migration of `sequencer`:

1. Port `sequencerEvents` to C. Keep `_sequencer.py` under `tests/` as a
   reference implementation.
2. Test the C function against it over many seeds, parameter sets and
   block splits. Existing projects must render the same notes, sample for
   sample.
3. Switch `LiveEngine`, `project.cpp` and `project.py` to the C function.
   Delete `sequencer.h`'s generator and `src/minihost/_sequencer.py`.

## Step 2: the pattern node

### Project format

```json
{
  "id": "pat",
  "kind": "pattern",
  "loop_beats": 4.0,
  "channel": 1,
  "notes": [
    {"beat": 0.0, "length": 0.5, "note": 60, "velocity": 100},
    {"beat": 1.0, "length": 0.5, "note": 63, "velocity": 90}
  ]
}
```

Q1 asks whether `notes` should be objects, as above, or compact arrays
`[beat, length, note, velocity]`.

### Semantics

- **Timing.** A note at `beat` b in loop k starts at sample
  `llround((k * loop_beats + b) * 60 * sample_rate / bpm)`, the rounding
  the sequencer uses. Beats are stored exactly; any grid snap is the
  editor's job.
- **Loop end.** A note that extends past `loop_beats` (Q2): cut at the
  loop end, or wrap into the next loop.
- **Order at one sample.** Note-off before note-on. A repeated pitch then
  retriggers instead of being cut by its own earlier note-off.
- **Overlapping notes of one pitch.** Q3: allow, or reject at load.
- **Tempo changes.** As the sequencer: positions follow the current
  tempo, so a change moves the grid. `LiveEngine` already sends note-offs
  for sounding notes when the grid moves; the pattern reuses that path.
- **Channel.** One per node, 1-16. Q4 asks about per-note channels.

### Validation

Project files are input from outside, so both loaders reject them
rather than clamping: a pattern that silently loses notes is wrong
output.

- `loop_beats` finite, in (0, 1024].
- At most 4096 notes (Q5).
- Each note: `beat` in [0, `loop_beats`), `length` finite and > 0,
  `note` 0-127, `velocity` 1-127.
- Loaders sort by `beat` before calling `mh_pattern_events`, which
  requires sorted input.

### Live edits

An edit replaces the node's note list between audio chunks, as
`LiveEngine::updateSequencer` does for the sequencer. Notes sounding at
the swap get note-offs, so none hang. The test pattern is
`test_live_edit_switches_the_melody_without_hung_notes`.

## Step 3: freeze a sequencer into a pattern

One loop of a sequencer is `steps * rate` beats. Freezing writes those
notes into a new `pattern` node and reconnects the sequencer's MIDI edges
to it.

Q6: with `mutate > 0` the output does not repeat. Either freeze one
loop, freeze N loops into one long pattern, or refuse.

## Sequencer modes

One `sequencer` node kind, with two independent modes. A separate kind
per rhythm or pitch rule would repeat the generator, the dialog, the
preview and the parity tests; a mode shares the step grid, gate,
velocity, seed, `mutate` and the live-edit path.

| Field | Values | Default |
|-|-|-|
| `rhythm` | `random`, `euclidean` | `random` |
| `hits` | 0 to `steps` (euclidean only) | 4 |
| `rotate` | any integer, taken modulo `steps` (euclidean only) | 0 |
| `pitch` | `scale`, `fixed` | `scale` |
| `note` | 0-127 (fixed only) | 36 |

The defaults reproduce today's sequencer, so existing projects render the
same notes. The migration test in step 1 covers this. New fields are
clamped, as the existing sequencer fields are.

- **`random` rhythm** is today's rule: a step plays with probability
  `density`.
- **`euclidean` rhythm** spreads `hits` over `steps` as evenly as
  possible. Step i plays if `((i mod steps + rotate) * hits) mod steps <
  hits`. Over every `steps` from 1 to 32, this gives the Bjorklund
  pattern or a rotation of it (checked 2026-12-04), so `rotate` reaches
  the canonical form. Example: 3 hits over 8 steps is `x..x..x.`.
  `density` is ignored (Q10).
- **`scale` pitch** is today's rule: a scale degree from `root`,
  `scale` and `octaves`.
- **`fixed` pitch** plays `note` on every hit. `root`, `scale` and
  `octaves` are ignored. Velocity stays random within its range.
- **`mutate`** today re-hashes on/off, pitch and velocity together. In
  `euclidean` rhythm it changes only pitch and velocity, so the rhythm
  stays euclidean (Q11).

A drum machine is several `fixed` + `euclidean` sequencers on channel 10,
merged with `midi_merge` into one drum plugin:

```json
{"id": "kick", "kind": "sequencer", "steps": 16, "rate": 0.25,
 "rhythm": "euclidean", "hits": 4, "pitch": "fixed", "note": 36,
 "channel": 10}
```

Add the modes with step 1, so `MH_SequencerParams` is defined once
with all its fields rather than changed in a later ABI version.

Not included: an arpeggiator, which transforms incoming notes and
belongs with the MIDI transforms; and chords per step, which would be a
third mode if wanted.

## Sequencer UI

Today a `sequencer` node has a settings dialog (12 fields, set in
`makeSequencer` in `node_registry.cpp`) and a one-line label. Its notes
are not visible: choosing a seed is trial and error by ear. The dialog
shows the mode fields that apply: `hits` and `rotate` for `euclidean`,
`note` for `fixed`. `TODO.md`
("Desktop: visual nodes, follow-ups") asks whether it becomes a visual
node. This section answers yes.

1. **Step preview.** Make `sequencer` a visual node (`visual_size` in its
   registry entry). Its body draws one column per step: empty when the
   step is off, a bar at the note's height when on, shaded by velocity.
   Notes depend only on the parameters and seed, so the preview is exact
   and is computed on the message thread, not the audio thread. While
   live, a playhead marks the current step. With `mutate > 0` the notes
   vary per loop; the preview draws the base pattern and Q9 asks how to
   show the variation.
2. **Faster controls.** A "new seed" action on the node, and sliders for
   `density` and `mutate`. These are the values tuned by ear; the dialog
   keeps the rest.
3. **Freeze to pattern** (step 3). Hand edits happen in the pattern
   editor; the sequencer gets no note editing of its own.

The step preview and the pattern editor both draw notes on a pitch-time
grid. Build the preview first and share its drawing code with the editor.

## Step 4: `.mid` import and export

- Import reads a `.mid` into a pattern. `mh_midi_file_load` already
  decodes to `MH_MidiEvent`s; pairing note-ons with note-offs and
  converting to beats is new.
- Export needs a writer in C or in the desktop app. Python's `MidiFile`
  can already save.
- Q7: one track per pattern, or merge tracks on import.

## Step 5: the editor

- A desktop window or canvas panel, opened from a `pattern` node.
- Grid: pitch on one axis, beats on the other, with snap (1/4 to 1/64 beat).
- Operations: add, delete, move, resize notes; set velocity; select
  several; change `loop_beats`.
- Undo: each edit is one snapshot in the existing whole-document undo.
- Live: an edit applies through the live-edit path above while playing.
- Accessibility: every operation reachable from the keyboard, and notes
  readable as a list for screen readers. Q8 asks how far this goes in
  the first version.

Q8 also covers piano roll vs step grid: a piano roll places notes at any
length; a step grid is one note per step, like the sequencer. The
format above supports both; the first editor should pick one.

## Testing

- C functions: event times and order against hand-computed cases; block
  splits give the same events as one call; loop wrap; tempo change.
- Sequencer migration: C output equals the old reference over a seed
  sweep, as in step 1.
- Pattern parity: the desktop offline render and `project.py` produce the
  same MIDI log for one project, as `test_desktop_render_parity.py` does
  for audio.
- Validation: each rule rejects with a message naming the node and field.
- Live: an edit while playing leaves no hung notes.
- Editor: driven through `--canvas-script`, as the existing canvas tests
  are.

## Order of work

0. Change the clip-editing non-goal in `docs/dev/desktop_app_todo.md` to
   allow loop-based note patterns while still excluding a timeline.
1. Move sequencer generation into `libminihost` (step 1), with the
   rhythm and pitch modes.
2. Sequencer step preview and controls (Sequencer UI, items 1-2). This
   needs only step 1, since the preview calls the same generator.
3. Add `mh_pattern_events` and the `pattern` node in both loaders, with
   no editor.
4. Add freeze.
5. Build the editor, reusing the preview's grid drawing.
6. Add `.mid` import and export.

Items 1 and 3 change the C ABI (minor bump each). Item 3 adds a project
node kind; `minihost_project_version` stays 1, since older readers
already reject unknown kinds. Item 1 adds sequencer fields; an older
reader ignores them and plays the `random` + `scale` defaults; see the
note under Open questions.

## Open questions

1. `notes` as objects or as compact arrays?
2. A note past the loop end: cut, or wrap?
3. Overlapping notes of one pitch: allow, or reject?
4. Per-note MIDI channel, or one per node?
5. Note limit: is 4096 enough?
6. Freezing a mutating sequencer: one loop, N loops, or refuse?
7. `.mid` import: one track, or merge tracks?
8. First editor: piano roll or step grid, and how much keyboard and
   screen-reader support in the first version?
9. Sequencer preview with `mutate > 0`: draw only the base pattern, or
   also mark the steps that may vary?
10. `euclidean` rhythm: ignore `density`, or use it to drop hits at
    random?
11. `mutate` in `euclidean` rhythm: pitch and velocity only, or the
    rhythm too?

An older reader ignoring the new sequencer fields would play a euclidean
drum lane as a random melody. Either bump `minihost_project_version`, or
make older readers reject unknown sequencer fields. Today both loaders
read only the fields they know.
