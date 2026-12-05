# Step sequencer

Status: implemented 2026-12-04. Open questions Q1-Q6 are at the end.

Goal: a `step_sequencer` node that plays several sequencer lanes as one
MIDI source and is edited in its node body. A drum kit is one node with
a lane per drum; a lane can also be a hand-entered bass line. Each lane
is drawn by hand or generated (random, euclidean), and editing a
generated lane makes it hand-drawn.

Decisions (2026-12-04):

- **Composition is built into the app.** The user adds one
  `step_sequencer`, not N `sequencer` nodes and a `midi_merge` (5 nodes
  and 5 edges for 4 drums in `build/out/demo/euclid_demo.json`). Chains
  (`docs/dev/chains.md`) were not used: a chain is assembled by the user
  and edited by opening it.
- **The `sequencer` node stays**, as the one-lane generative source. A
  lane of a `step_sequencer` has the same settings (`MH_SequencerParams`).
- **Notes are edited in the node body**, not in the properties sidebar.
- **Hand-drawn hits are a rhythm mode** (`steps`), not a separate data
  model, so a lane switches between drawn and generated in place.
- **Per-cell velocity and pitch** are stored from the start, so
  `MH_SequencerParams` is defined once before C ABI 2.12.0 is released.
- **Steps, rate and gate are per lane** (polymeter: 12 triplet steps
  against 16 sixteenths). **Channel is per node**: one node feeds one
  instrument.

Out of scope: chords that change per step (several fixed-pitch lanes
give a fixed voicing), a piano roll, a timeline, recording.

## Current state

- `sequencer` (one lane) generates notes from a seed. Its generator is
  in libminihost (`minihost_sequencer.h`, C ABI 2.12.0, minihost 0.13.0); the
  desktop app and `project.py` call it. Rhythm modes: `random`,
  `euclidean`, `steps`. Pitch modes: `scale`, `fixed`, `steps`.
- The C graph has no tempo. A MIDI source compiles to an
  `MH_NODE_MIDI_INPUT`; `LiveEngine`, the desktop offline renderer and
  `project.py` compute its events per block and push them with
  `mh_graph_set_midi_input_events`.
- Live edits reach the audio thread through `RtParamQueue`, which copies
  fixed-size values (`LiveEngine::updateSequencer`).
- Visual nodes (`NodeKindEntry::visual_size`) draw in their body and are
  resizable. `step_sequencer` is the only kind whose body takes clicks.

## Lane modes

Added to `MH_SequencerParams`, so the single `sequencer` gets them too:

| Field | Values | Meaning |
|-|-|-|
| `rhythm` | `random`, `euclidean`, `steps` | `steps`: step i plays if cell i is on |
| `pitch` | `scale`, `fixed`, `steps` | `steps`: step i plays its cell's note |
| `cells` | up to 64 on/off | used by `steps` rhythm |
| `cell_velocity` | up to 64 values, 0-127 | a nonzero value replaces the generated velocity |
| `cell_note` | up to 64 values, 0-127 | used by `steps` pitch |
| `mute`, `solo` | true, false | if any lane is soloed, only soloed lanes play; mute wins over solo |

- In `steps` rhythm, `mutate` varies only what is generated (velocity
  where the cell's is 0, pitch unless `steps` pitch), as in `euclidean`.
- Every note lasts at least one sample. Before, a note shorter than half
  a sample (gate 0.01 at a step under 50 samples) had its note-off at its
  note-on's sample. The guarantee lets merged lanes sort by (sample,
  note-off first) without cutting such a note.

Project format, a lane as a `sequencer` node holds it:

```json
{"rhythm": "steps", "cells": "x...x...x...x...",
 "cell_velocity": [120, 0, 0, 0, 90], "pitch": "fixed", "note": 36}
```

`cells` is a string of `x` and `.`, one per step; `cell_velocity` and
`cell_note` are arrays, missing entries 0. Longer than `steps` is
ignored, as cells past `steps` do not play.

## The `step_sequencer` node

```json
{
  "id": "drums",
  "kind": "step_sequencer",
  "channel": 10,
  "lanes": [
    {"name": "kick", "steps": 16, "rate": 0.25, "rhythm": "euclidean",
     "hits": 4, "pitch": "fixed", "note": 36},
    {"name": "hat", "steps": 16, "rate": 0.25, "rhythm": "steps",
     "cells": "..x...x...x...x.", "pitch": "fixed", "note": 42}
  ]
}
```

- A lane takes the `sequencer` fields, except `channel`, plus `name`.
- At most 16 lanes (Q1). Each lane's `channel` is the node's.
- It compiles to one `MH_NODE_MIDI_INPUT`.

C API, alongside `mh_sequencer_events`:

```c
// All lanes' events at absolute samples [s0, s1), merged in time order,
// note-offs first at one sample. Same capacity rule as
// mh_sequencer_events. No allocation.
int mh_sequencer_lanes_events(const MH_SequencerParams* lanes, int num_lanes,
                              double sample_rate, double bpm,
                              int64_t s0, int64_t s1,
                              MH_MidiEvent* out, int capacity);
```

## Editing in the node body

`step_sequencer` is a visual node: one row per lane, a label column, then
one cell per step, drawn from `mh_sequencer_step`.

| Action | Effect |
|-|-|
| Click a cell | Toggle it; on is velocity 100. A generated lane first becomes `steps` with the cells it showed. The grid takes the keyboard |
| Drag across cells | Paint, or erase if the first cell was on |
| Shift+drag up/down on an on cell | Its note, a semitone per 4 pixels. The lane first becomes `steps` pitch with the notes it played |
| Shift+drag left/right on an on cell | Its velocity, one per pixel |
| Type A-G, or 0-9, after clicking a cell | Its pitch in the note's octave, or its octave. Turns the step on |
| Right-click a lane | Euclidean..., Random..., Re-roll Seed, Clear, Steps and Rate..., Fixed Note..., Scale Pitch..., Rename..., Add Lane, Delete Lane |
| Click "+" under the lanes | Add a lane at C3, copying the last lane's steps and rate |
| Return on a step, or right-click it, Edit Step... | An editor under the step: note (`Eb2` or `39`, C2 = 36) and velocity (1-127). Tab moves, Return applies both as one undo step and turns the step on, Escape cancels. Invalid input marks the field and stays open |
| Play a note on the MIDI input | Sets the cursor's step (note and velocity played) and moves the cursor on; or sets the selected steps; or fills the open step editor's note |
| Cmd+click a cell, Cmd+drag across cells | Toggle a step in the selection; select lanes by steps |
| Click M or S in a lane label | Mute or solo the lane |
| Drag the header or a lane label | Move the node, as today |

- An on cell shows its note name (C2 = 36), or the pitch class when the
  cell is too narrow, and its velocity as a bar along its bottom.
- Cells are square, 28 pixels at scale 1 with 11-pixel text. Resizing
  scales the grid as one (cells, label column, toggles, fonts): the
  node's height follows its width and lane count, and a resize drag
  takes whichever of width or height moved more. Adding a lane adds a
  row. A lane with fewer steps than the longest ends early, so a step
  is the same size in every lane.
- A lane wraps every 16 steps: 40 steps take 3 rows, labelled 17-32 and
  33-40, and a line separates wrapped lanes. Up/Down move through a
  lane's rows, then to the next lane in the same column. Wrapping was
  chosen over pages: every step stays visible at a readable size.
- While a Shift+drag runs, the value shows above the cell.
- Shift+drag picks note or velocity by its first 3 pixels and keeps it.
- MIDI note entry: `LiveEngine`'s input callback copies note-ons to a
  second lock-free ring, which `MainWindow` drains at 60 Hz into
  `CanvasComponent::gridNoteIn`. A step holds one note, so a chord
  enters its notes on consecutive steps. Rests: move the cursor with
  the arrows.
- A selection holds steps of one node, as (lane, step). Every edit
  (keys, Shift+drag on a selected step, the step editor) applies to all
  of them as one undo step; without a selection it applies to the
  cursor's step. The step editor shows a value its steps share, else an
  empty "mixed" field that keeps each step's value. A plain click or
  arrow drops the selection; Escape drops it, then leaves the grid.
- Earlier layouts, removed (2026-12-05): bar height as velocity with
  note numbers at 8 pixels (illegible); a shared velocity strip under
  the lanes (read as one velocity per column); bar height as pitch
  (1-2 pixels a semitone in a 26-pixel cell).
- Shift on an off cell, and Cmd, keep their canvas meaning (extend the
  selection).
- Euclidean... and Steps and rate... open a small popup at the lane.
- Undo: one step per click, drag or menu action.
- Keyboard: Return on the selected node, or a click on a cell, enters its
  grid; arrows move a cell cursor, Shift+arrows select a range, Return
  opens the step editor, Space toggles, Delete clears,
  Alt+Up/Down change the note by a semitone and Alt+Left/Right the
  velocity by 8, A-G and 0-9 set the note, N opens the step editor, M mutes and S
  solos the lane, L opens the lane menu, Escape leaves. Arrows nudge the
  node only outside the grid. A screen reader reads the node's
  description as "hat, step 3, on, velocity 110, note F#2".
- Generated lanes are marked in the label: `E4` (euclidean, 4 hits) or
  `~` (random). A lighter column marks each beat.
- Playhead: while playing, each lane outlines its current step.
- The properties sidebar shows only `id` and `channel`.

## Live edits

Done 2026-12-04. `LiveEngine::updateStepSequencer` pushes all lanes of
a node through `RtParamQueue` as one value: a fixed array of 16 lanes and
a count, so adding or removing a lane is also one update. A `sequencer`
is the same structure with one lane. An edit releases every note the node
is sounding, not only the changed lane's; tracking voices per lane was
not worth the state. Lane, name and channel edits do not restart Live
(`liveTopologyFingerprint` ignores them).

## Order of work

1. C: `steps` modes, per-cell fields, the one-sample minimum,
   `mh_sequencer_lanes_events`. Both loaders read `step_sequencer`;
   offline parity test (desktop vs `project.py`).
2. Done: live playback and lane edits.
3. Done: node body: rows, playhead, click and paint, velocity drag, lane
   menu, undo, keyboard. Tested through `--canvas-script`
   (`tests/test_desktop_step_grid.py`; ops `grid` and `lane_menu`).
4. Done: note and velocity per cell (Shift+drag, typed notes, Alt+arrows).
5. Done: `examples/projects/14_step_sequencer.json` replaces the
   five-sequencer demo: two nodes (drums on channel 10, bass on 1) into
   DLSMusicDevice. Its desktop and Python renders are identical.

## Testing

- Lanes: merged output equals each lane's `mh_sequencer_events` merged
  by (sample, note-off first); block splits; polymeter lanes.
- `steps` modes: cells, cell velocity and cell note play as stored;
  cells past `steps` ignored; `mutate` leaves drawn cells alone.
- Old projects: `tests/_sequencer_ref.py` parity still holds.
- Parity: desktop and `project.py` render one `step_sequencer` project
  identically.
- Validation: unknown modes, more than 16 lanes, a lane `channel`, and
  bad `cells` characters are rejected.
- Live: lane edits leave no hung notes. Canvas: editing through
  `--canvas-script`.

## Open questions

1. Is 16 lanes per node enough?
2. Done 2026-12-04: per-lane `mute` and `solo`, saved in the project and
   applied in `mh_sequencer_lanes_events`, so all three renderers share
   the rule. Filtering lanes in each caller was the alternative.
3. Swing (per node or per lane)?
4. Should a lane's pitch also be transposable from the node, so a bass
   lane follows a key change?
5. `.mid` export of one loop of all lanes?
6. Done 2026-12-05: a `sequencer` node's menu has Convert to Step
   Sequencer. The node keeps its id, so cables and place carry over.
