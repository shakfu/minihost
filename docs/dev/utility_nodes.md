# Utility processing

Status: proposal, 2026-12-02. Nothing here is implemented.

Which non-plugin DSP minihost should offer, and in what form.
[new_nodes.md](new_nodes.md) rejected built-in EQ, dynamics, reverb, pan
and width: a plugin does each. This note keeps that rule for processing
with character. It revisits the small utility operations: pan, mid/side,
mono, width, polarity and DC removal.

## Findings

1. **All but one are already expressible.** `pick_channel`, `gain`,
   `mix` and `merge_channels` build every utility below except DC
   removal. Polarity needs nothing: `gain` accepts negative values in
   the C graph, in `project.py` and in the desktop dialog.
2. **What is missing is ergonomics, not capability.** A width control is
   5 nodes, and its two coefficients must be worked out by hand.
3. **A built-up utility costs memory and copies.** Every node with two or
   more wired inputs gets one latency-compensation ring per input
   (`mh_graph_compile`, step 7), whether or not anything upstream has
   latency. A ring holds 2^15 samples per channel: 128 KiB per mono
   input. The width chain below has two 2-input mixes: 4 rings, 512 KiB,
   and every sample copied through a ring.
4. **No built-in parameter can be automated.** Automation lanes target
   plugin nodes only (`_automation.parse` in `project.py`), and chain
   macro parameters are planned, not built ([chains.md](chains.md)). A
   pan sweep is impossible today whatever form pan takes.

## Recipes with existing nodes

The fixed gains are computed when the utility is inserted.

| Utility | Nodes | Gains |
|-|-|-|
| Polarity | `gain` | -1 |
| Polarity of one channel | `pick_channel`, `gain`, `merge_channels` | -1 on that channel |
| Mono sum (stereo to 1 ch) | 2 `pick_channel`, `mix(2, 1)` | 0.5, 0.5 |
| Pan (1 ch to 2, constant power) | 2 `gain` (1 ch), `merge_channels(2)` | L = cos t, R = sin t, t = (p + 1) pi / 4, p in [-1, 1]; centre -3.01 dB |
| Balance (2 ch) | 2 `pick_channel`, 2 `gain`, `merge_channels(2)` | b > 0: L x (1 - b); b < 0: R x (1 + b) |
| M/S encode | 2 `pick_channel`, 2 `mix(2, 1)`, `merge_channels(2)` | M: 0.5, 0.5; S: 0.5, -0.5 |
| M/S decode | as encode | L: 1, 1; R: 1, -1 |
| Width w | 2 `pick_channel`, 2 `mix(2, 1)`, `merge_channels(2)` | L': (1 + w)/2, (1 - w)/2; R': (1 - w)/2, (1 + w)/2 |

Width folds encode, scale S by w, and decode into one 2x2 matrix, so it
needs no separate M/S stage. w = 1 is identity and w = 0 is mono.

DC removal is the exception. It is a one-pole high-pass filter,
y[n] = x[n] - x[n-1] + R y[n-1], with feedback one sample long. A graph
loop must be at least one block long (`delay`), so it cannot be built
from nodes.

## Options

| | Bundled chains | Native C nodes | Bundled plugins |
|-|-|-|-|
| New node kinds | 0 | 6 | 0 |
| C API, Python, desktop, parity tests | none | each kind, both renderers | none |
| Automatable | no (until chain macros exist) | no (until parameters exist) | yes |
| Memory and copies | rings per fan-in (finding 3) | one buffer per node | one plugin instance |
| Editable | open the chain, edit gains | Properties | plugin editor |
| Works with nothing installed | yes | yes | only if shipped with the app and wheel |

## Recommendation

1. **Ship the recipes as bundled chains.** Mono, Pan, Balance, M/S
   Encode, M/S Decode and Width are each a `.mhchain` file in the repo,
   installed beside the app as `examples/` already is. This needs a
   second, read-only search path in `chain_library` (desktop and Python)
   and a "Built-in" section in the chain menu. Inserting copies the chain
   into the project, so `minihost.render_project` renders it with no
   change. Parameters (pan position, width) are typed in when inserting,
   and the chain is written with the computed gains.
2. **Build `dc_block` as the one native node.** `channels` and
   `cutoff_hz` (default 10 Hz), with R = exp(-2 pi cutoff_hz / sample_rate)
   and state per channel. It is implemented once in `mh_graph`, so both
   renderers match, as `delay` does. Build it when DC offset turns up
   in practice. Until then it is a candidate.
3. **Skip compensation rings where no input can have latency.** If no
   plugin is upstream of any input to a fan-in node, its rings stay at
   delay 0 forever. Compile can leave them out, which removes the cost in
   finding 3 for every pure-routing graph, not only utilities.
   Plugins can change latency at runtime, so the test is "a plugin
   upstream", not "a plugin with latency now".
4. **Revisit native pan and width nodes when built-in parameters become
   automatable.** Then one node with a meaningful parameter (`pan`,
   `width`) beats a chain of fixed gains. That is the trigger, not
   convenience alone.

Rejected:

- **Native nodes for all six now.** Six kinds through the whole stack (as
  `delay` took) for operations the graph already expresses, with no
  automation to show for it.
- **Utilities as bundled plugins.** An editor, state and plugin loading
  for a 2x2 gain matrix. Plugins remain the route for processing with
  character ([new_nodes.md](new_nodes.md)).

## Open questions

- Pan law: constant power (-3 dB at centre) only, or also -4.5 dB and
  -6 dB (linear)? Linear sums to mono without a level change.
- Is a parameter typed in at insertion acceptable, given it can then only
  be changed by editing the chain's gains? If not, chain macro parameters
  ([chains.md](chains.md)) come first.
- Automation of non-plugin parameters (`gain`, `mix` gains, `delay`
  samples, `test_signal` level) is the prerequisite for every movable
  utility. Track it as its own design question?
