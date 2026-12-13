"""Project file loader / renderer for the v2 graph executor.

A project file is a JSON document describing a `PluginGraph`: which plugin /
input / output / mix nodes exist, how they're connected, and where the
input audio comes from / output audio goes. Schema v1:

    {
      "minihost_project_version": 1,
      "sample_rate":  48000,
      "block_size":   512,
      "duration_seconds": 5.0,
      "nodes": [
        {"id": "in",  "kind": "input",  "channels": 2,
         "source": "in.wav"},
        {"id": "fx",  "kind": "plugin", "path": "Plug.vst3"},
        {"id": "out", "kind": "output", "channels": 2,
         "sink": "out.wav", "bit_depth": 24}
      ],
      "edges": [
        {"src": "in", "dst": "fx", "dst_port": 0},
        {"src": "fx", "dst": "out", "dst_port": 0}
      ]
    }

Schema notes:
    - Node IDs are user-readable strings; mapped to PluginGraph NodeIds at
      load time.
    - Input nodes have a `source` path (WAV/FLAC/MP3/Vorbis -- whatever
      mh_audio_read supports). By default an input file must have the
      project's sample_rate (a mismatch is an error). Set optional
      `resample: true` on the input to convert a mismatched file to the
      project rate at load time (via the shared mh_audio_resample).
      Optional `resample_quality`: "best" (default), "medium" or
      "fastest"; see `audio_io.resample`.
    - Output nodes have a `sink` path (WAV/FLAC). Optional `bit_depth`
      (default 24).
    - Optional top-level `automation`: a list of
      `{"node": plugin_id, "param": index or name, "points": [[seconds,
      value], ...]}`. Values are normalized (0..1) and ramp linearly
      between points. See `_automation`.
    - Plugin nodes have a `path`. Optional `state_b64` for persisted
      plugin state. Optional `bypass: true` passes audio and MIDI
      through and adds no latency. Plugin's I/O channel counts are read from the
      plugin itself; the schema does not duplicate them.
    - Every path in a project -- input `source`, output `sink`, plugin
      `path`, MIDI `source` / `sink` -- is relative to the directory
      holding the project file, not to the process working directory.
      An absolute path is used as given.
    - Mix nodes have `num_inputs` and `channels`. Optional `gains` array
      of length num_inputs (default all 1.0).
    - MIDI routing uses a second edge class and dedicated node kinds:
        - `midi_input`: an offline MIDI source. Optional `source` path to
          a .mid file (read at the project sample rate); with no source
          the node produces no events (e.g. a desktop live node).
        - `midi_output`: an offline MIDI sink. Optional `sink` path to a
          .mid file; with no sink the node drains and discards.
        - `midi_filter` (`min_note`/`max_note`/`channel_mask`),
          `midi_transpose` (`semitones`), `midi_velocity_curve`
          (`gamma`), `midi_channel_map` (`map`: 16 output channels,
          -1 drops), `midi_cc_map` (`src_cc`, `dst_cc`, `out_min`,
          `out_max`): per-event MIDI processors.
        - `midi_merge` (`num_inputs`): fan-in for MIDI streams; wire each
          source to a numbered `dst_port`.
      MIDI edges live in the same `edges` list, tagged `"kind": "midi"`
      (audio edges are the default / `"kind": "audio"`). A MIDI edge can
      drive any plugin node that accepts MIDI.
    - Routing nodes: `gain` (`channels`, `gain`), `bus` (`channels`),
      `pick_channel` (`in_channels`, `channel_index`) and `merge_channels`
      (`out_channels`, one mono input per `dst_port`).
    - `delay` (`channels`, `samples`): the input `samples` samples later.
      A delay of at least `block_size` samples may close a cycle, so the
      graph can hold a feedback loop. See docs/dev/new_nodes.md.
    - `test_signal` (`channels`, `type`): a source with no input file.
      `type` is `sine` (`freq`), `noise` (`seed`), `sweep` (`f0`, `f1`,
      `length_seconds`) or `impulse`; all take `level_db` (peak, <= 0)
      and `repeat_seconds` (0 = once). A project whose only sources are
      test signals needs `duration_seconds`.
    - `sequencer`: a MIDI source that plays notes in a scale on the step
      grid of the top-level `bpm` (default 120). Fields as written by the
      desktop app (`steps`, `rate`, `root`, `scale`, `octaves`, `density`,
      `gate`, `velocity_min`, `velocity_max`, `mutate`, `seed`, `channel`,
      `rhythm`, `hits`, `rotate`, `pitch`, `note`, `cells`, `cell_velocity`,
      `cell_note`); notes match the desktop's renders sample for sample.
    - `step_sequencer` (`channel`, `lanes`): 1-16 sequencer lanes, each
      with the `sequencer` fields except `channel`, plus `name`, `mute`
      and `solo`, played as one MIDI source. See docs/dev/note_patterns.md.
    - `device_output` takes optional `protect` (default true): in Live, a
      chunk with a NaN or infinite sample is muted and the device sum is
      clipped to +-1. It has no effect offline.
    - Live-only nodes load and render as in the desktop's offline render:
      `device_input` and `metronome` are silent, `device_output`, `meter`
      and `scope` (`channels`, `window_ms`) are discarded, `midi_monitor`
      drops its events, and `midi_clock` sends nothing. A project
      still needs one file `output` to render.
    - `duration_seconds` is optional; when omitted, the render length is
      the maximum length across input source files. If both are missing
      (no input nodes, no duration), loading fails.
    - `chain`: a saved subgraph (`nodes`, `edges`), expanded at load into
      nodes with ids `<chain id>/<inner id>`. Its `audio_inlet`,
      `audio_outlet`, `midi_inlet` and `midi_outlet` nodes are its only
      connections. See
      `chain_library` and docs/dev/chains.md.
    - Optional `layout` object: `{node_id: {"x": float, "y": float}}`,
      plus `w` and `h` for a visual node the desktop user resized.
      Used by the desktop app's node-graph canvas to remember user-
      edited node positions. Missing entries auto-layout; old project
      files without `layout` continue to parse unchanged.

Every node kind the desktop app writes is accepted, so a project built in
the app renders here with the same result (tests/test_project_desktop_kinds.py).
Still omitted from both: plugin sidechain buses
(tracked in docs/dev/desktop_app_todo.md).
"""

from __future__ import annotations

import base64
import binascii
import json
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import minihost
from minihost import _automation, _sequencer, audio_io, chain_library
from minihost.render import midi_file_to_events


def _np():
    """Lazy-import numpy. The project loader is the only render-path
    code path that needs it; importing at module load breaks the
    numpy-optional invariant exercised by tests/test_numpy_optional.py."""
    import numpy as np

    return np


SCHEMA_VERSION = 1


# -- exceptions -------------------------------------------------------- #


class ProjectError(ValueError):
    """Schema or referenced-file errors while loading a project."""


# -- data classes used internally ------------------------------------- #


@dataclass
class _InputNode:
    id: str
    channels: int
    source: Path
    # When True, a file whose sample rate differs from the project rate is
    # resampled to the project rate at load time (via the shared
    # mh_audio_resample). When False (default), a mismatch is an error --
    # the project renderer is otherwise strict about input rates.
    resample: bool = False
    resample_quality: str = "best"
    audio: "Any" = field(repr=False, default=None)  # np.ndarray, lazy-typed


@dataclass
class _OutputNode:
    id: str
    channels: int
    sink: Path
    bit_depth: int = 24


@dataclass
class _PluginNode:
    id: str
    path: Path | None = None
    state_b64: str | None = None
    # base64-encoded juce::PluginDescription XML. Set for plugins with no
    # usable file path (AudioUnits); loaded via Plugin.from_descriptor.
    descriptor: str | None = None
    bypass: bool = False
    plugin: minihost.Plugin | None = field(repr=False, default=None)


@dataclass
class _MixNode:
    id: str
    num_inputs: int
    channels: int
    gains: list[float] = field(default_factory=list)


@dataclass
class _MidiInputNode:
    id: str
    # Offline MIDI source (.mid). Optional: a node authored for the live
    # desktop carries a port_name instead and has no offline source, in
    # which case it produces no events during an offline render.
    source: Path | None = None
    # Absolute (sample_offset, status, data1, data2) events, loaded from
    # `source` at the project sample rate.
    events: list[tuple[int, int, int, int] | tuple[int, bytes]] = field(
        default_factory=list, repr=False
    )
    node_id: int = -1


def _shift(
    ev: tuple[int, int, int, int] | tuple[int, bytes], delta: int
) -> tuple[int, int, int, int] | tuple[int, bytes]:
    """`ev` with `delta` added to its sample offset."""
    if len(ev) == 2:
        return (ev[0] + delta, ev[1])
    return (ev[0] + delta, ev[1], ev[2], ev[3])


@dataclass
class _MidiOutputNode:
    id: str
    # Offline MIDI sink (.mid). Optional: with no sink the node still
    # exists (drains and discards), so a desktop-authored live project
    # loads and renders without error.
    sink: Path | None = None
    # Absolute events captured across the render, written to `sink`.
    captured: list[tuple[int, int, int, int] | tuple[int, bytes]] = field(
        default_factory=list, repr=False
    )
    node_id: int = -1


@dataclass
class _MidiProcessorNode:
    id: str
    # Dict passed straight to PluginGraph.add_midi_processor
    # (op + op-specific fields).
    params: dict


@dataclass
class _MidiMergeNode:
    id: str
    num_inputs: int


@dataclass
class _LiveOnlyAudioNode:
    """A node with audio only in the desktop's live mode. Offline, an input
    of this kind (`device_input`, `metronome`) is silent and an output
    (`device_output`, `meter`, `scope`) is discarded."""

    id: str
    channels: int


@dataclass
class _RoutingNode:
    """`gain`, `bus`, `pick_channel`, `merge_channels` or `delay`."""

    id: str
    kind: str
    channels: int = 2  # gain, bus
    gain: float = 1.0  # gain
    in_channels: int = 2  # pick_channel
    channel_index: int = 0  # pick_channel
    out_channels: int = 2  # merge_channels
    num_inputs: int = 1  # bus: 0 for a chain port with no cable in
    samples: int = 0  # delay


@dataclass
class _SignalNode:
    id: str
    channels: int
    # Keyword arguments for PluginGraph.add_signal.
    params: dict


@dataclass
class _SequencerNode:
    """A `sequencer` (one lane) or a `step_sequencer` (several)."""

    id: str
    lanes: list[_sequencer.SequencerParams]
    node_id: int = -1


@dataclass
class LoadedProject:
    """Result of `load_project`. Holds the built (compiled) PluginGraph,
    references to the Plugin objects (so the caller can keep them
    alive), and the per-output sink metadata needed for render."""

    graph: minihost.PluginGraph
    sample_rate: int
    block_size: int
    duration_frames: int
    inputs: list[_InputNode]
    outputs: list[_OutputNode]
    plugins: list[_PluginNode]
    # MIDI source/sink nodes participating in the offline render. The
    # renderer stages each input's per-block events and drains each
    # output, writing any node that has a `sink` to a .mid file.
    midi_inputs: list[_MidiInputNode] = field(default_factory=list)
    midi_outputs: list[_MidiOutputNode] = field(default_factory=list)
    # Sequencer nodes; the renderer generates their notes per block.
    sequencers: list[_SequencerNode] = field(default_factory=list)
    # Live-only audio nodes: silent inputs and discarded outputs. The graph
    # still has them, so the renderer passes buffers for them.
    silent_inputs: list[_LiveOnlyAudioNode] = field(default_factory=list)
    discarded_outputs: list[_LiveOnlyAudioNode] = field(default_factory=list)
    # Tempo for sequencers (`bpm`, default 120).
    bpm: float = 120.0
    # Optional canvas layout. Keyed by node id; values are (x, y)
    # tuples in canvas coordinates. Missing entries auto-layout.
    layout: dict[str, tuple[float, float]] = field(default_factory=dict)
    # Parameter automation: graph node id -> lanes of (param index,
    # change samples, values). See `_automation`.
    automation: dict[int, list[tuple[int, list[int], list[float]]]] = field(
        default_factory=dict
    )


# -- loader ----------------------------------------------------------- #


def load_project(project_path: str | Path) -> LoadedProject:
    """Load a project file and build a compiled `PluginGraph` from it.

    Returns a `LoadedProject` with the graph, the resolved input audio
    arrays, and the output sink metadata. Callers typically pass the
    result straight to `render_project_loaded` (which is what
    `render_project` does internally).

    Raises `ProjectError` for any schema or referenced-file issue.
    """
    project_path = Path(project_path)
    if not project_path.exists():
        raise FileNotFoundError(project_path)
    try:
        doc = json.loads(project_path.read_text())
    except json.JSONDecodeError as exc:
        raise ProjectError(f"invalid JSON: {exc}") from exc

    _require_field(doc, "minihost_project_version", int)
    if doc["minihost_project_version"] != SCHEMA_VERSION:
        raise ProjectError(
            f"unsupported project version "
            f"{doc['minihost_project_version']}: this build understands "
            f"version {SCHEMA_VERSION}"
        )

    sr = _require_field(doc, "sample_rate", (int, float))
    if not (math.isfinite(sr) and sr > 0):
        raise ProjectError(f"sample_rate must be positive, got {sr}")
    block = _require_int_at_least(doc, "block_size", 1)
    nodes_raw = _require_field(doc, "nodes", list)
    edges_raw = _require_field(doc, "edges", list)
    try:
        nodes_raw, edges_raw = chain_library.expand(nodes_raw, edges_raw)
    except ValueError as exc:
        raise ProjectError(str(exc)) from exc
    # Node ids with a cable in; a chain port without one passes silence.
    fed = {e.get("dst") for e in edges_raw if isinstance(e, dict)}
    duration_seconds = doc.get("duration_seconds")
    if duration_seconds is not None and not isinstance(duration_seconds, (int, float)):
        raise ProjectError("duration_seconds must be a number")
    if duration_seconds is not None and not (
        math.isfinite(duration_seconds) and duration_seconds >= 0
    ):
        raise ProjectError(
            f"duration_seconds must be non-negative, got {duration_seconds}"
        )

    bpm = doc.get("bpm", 120.0)
    if isinstance(bpm, bool) or not isinstance(bpm, (int, float)):
        raise ProjectError("bpm must be a number")
    if not (0.0 < bpm < 1000.0):
        raise ProjectError(f"bpm must be in (0, 1000), got {bpm}")

    project_dir = project_path.parent

    # First pass: parse nodes by kind.
    inputs: list[_InputNode] = []
    outputs: list[_OutputNode] = []
    plugins: list[_PluginNode] = []
    mixes: list[_MixNode] = []
    midi_inputs: list[_MidiInputNode] = []
    midi_outputs: list[_MidiOutputNode] = []
    midi_procs: list[_MidiProcessorNode] = []
    midi_merges: list[_MidiMergeNode] = []
    routing: list[_RoutingNode] = []
    sequencers: list[_SequencerNode] = []
    signals: list[_SignalNode] = []
    silent_inputs: list[_LiveOnlyAudioNode] = []
    discarded_outputs: list[_LiveOnlyAudioNode] = []
    node_by_id: dict[str, tuple[str, Any]] = {}  # id -> (kind, dataclass)

    for raw in nodes_raw:
        nid = _require_field(raw, "id", str)
        kind = _require_field(raw, "kind", str)
        if nid in node_by_id:
            raise ProjectError(f"duplicate node id {nid!r}")
        if kind == "input":
            in_node = _InputNode(
                id=nid,
                channels=_require_int_at_least(raw, "channels", 1),
                source=_resolve(project_dir, _require_field(raw, "source", str)),
                resample=_optional_field(raw, "resample", bool, False),
                resample_quality=_optional_field(raw, "resample_quality", str, "best"),
            )
            # Checked at load, not only when a resample happens, so a typo
            # fails the same way whatever the input file's rate.
            if in_node.resample_quality not in audio_io._RESAMPLE_QUALITY:
                raise ProjectError(
                    f"input {nid!r}: resample_quality must be one of "
                    f"{sorted(audio_io._RESAMPLE_QUALITY)}, got "
                    f"{in_node.resample_quality!r}"
                )
            inputs.append(in_node)
            node_by_id[nid] = ("input", in_node)
        elif kind == "output":
            out_node = _OutputNode(
                id=nid,
                channels=_require_int_at_least(raw, "channels", 1),
                sink=_resolve(project_dir, _require_field(raw, "sink", str)),
                bit_depth=_optional_field(raw, "bit_depth", int, 24),
            )
            _check_output_format(out_node)
            outputs.append(out_node)
            node_by_id[nid] = ("output", out_node)
        elif kind == "plugin":
            descriptor = raw.get("descriptor")
            if descriptor:
                # Descriptor-based (AudioUnit): path is optional.
                path_val = raw.get("path")
                pl_node = _PluginNode(
                    id=nid,
                    path=_resolve(project_dir, path_val) if path_val else None,
                    state_b64=_optional_field(raw, "state_b64", str, None),
                    descriptor=descriptor,
                )
            else:
                pl_node = _PluginNode(
                    id=nid,
                    path=_resolve(project_dir, _require_field(raw, "path", str)),
                    state_b64=_optional_field(raw, "state_b64", str, None),
                )
            pl_node.bypass = _optional_field(raw, "bypass", bool, False)
            plugins.append(pl_node)
            node_by_id[nid] = ("plugin", pl_node)
        elif kind == "mix":
            num_inputs = _require_int_at_least(raw, "num_inputs", 0)
            gains = raw.get("gains", [1.0] * num_inputs)
            if not isinstance(gains, list) or not all(
                isinstance(gv, (int, float)) and math.isfinite(gv) for gv in gains
            ):
                raise ProjectError(f"mix node {nid!r}: gains must be a list of numbers")
            mn = _MixNode(
                id=nid,
                num_inputs=num_inputs,
                channels=_require_int_at_least(raw, "channels", 1),
                gains=gains,
            )
            if len(mn.gains) != num_inputs:
                raise ProjectError(
                    f"mix node {nid!r}: gains length {len(mn.gains)} "
                    f"does not match num_inputs {num_inputs}"
                )
            mixes.append(mn)
            node_by_id[nid] = ("mix", mn)
        elif kind == "midi_input":
            src = raw.get("source")
            mi = _MidiInputNode(
                id=nid,
                source=_resolve(project_dir, src) if src else None,
            )
            midi_inputs.append(mi)
            node_by_id[nid] = ("midi_input", mi)
        elif kind == "midi_monitor":
            # Live-only event view; offline it drains and discards.
            mon = _MidiOutputNode(id=nid)
            midi_outputs.append(mon)
            node_by_id[nid] = ("midi_monitor", mon)
        elif kind == "midi_output":
            snk = raw.get("sink")
            mo = _MidiOutputNode(
                id=nid,
                sink=_resolve(project_dir, snk) if snk else None,
            )
            midi_outputs.append(mo)
            node_by_id[nid] = ("midi_output", mo)
        elif kind == "midi_filter":
            mp = _MidiProcessorNode(
                id=nid,
                params={
                    "op": 0,  # MH_MIDI_OP_FILTER
                    "min_note": _optional_field(raw, "min_note", int, 0),
                    "max_note": _optional_field(raw, "max_note", int, 127),
                    "channel_mask": _optional_field(raw, "channel_mask", int, 0xFFFF),
                },
            )
            midi_procs.append(mp)
            node_by_id[nid] = ("midi_processor", mp)
        elif kind == "midi_transpose":
            mp = _MidiProcessorNode(
                id=nid,
                params={
                    "op": 1,  # MH_MIDI_OP_TRANSPOSE
                    "transpose_semitones": _optional_field(raw, "semitones", int, 0),
                },
            )
            midi_procs.append(mp)
            node_by_id[nid] = ("midi_processor", mp)
        elif kind == "midi_velocity_curve":
            mp = _MidiProcessorNode(
                id=nid,
                params={
                    "op": 2,  # MH_MIDI_OP_VELOCITY_CURVE
                    "velocity_gamma": float(
                        _optional_field(raw, "gamma", (int, float), 1.0)
                    ),
                },
            )
            midi_procs.append(mp)
            node_by_id[nid] = ("midi_processor", mp)
        elif kind == "midi_channel_map":
            cmap = raw.get("map", list(range(16)))
            if (
                not isinstance(cmap, list)
                or len(cmap) != 16
                or not all(isinstance(v, int) and not isinstance(v, bool) for v in cmap)
            ):
                raise ProjectError(
                    f"midi_channel_map {nid!r}: map must be a list of 16 integers"
                )
            mp = _MidiProcessorNode(
                id=nid,
                params={"op": 3, "channel_map": cmap},  # MH_MIDI_OP_CHANNEL_MAP
            )
            midi_procs.append(mp)
            node_by_id[nid] = ("midi_processor", mp)
        elif kind == "midi_cc_map":
            mp = _MidiProcessorNode(
                id=nid,
                params={
                    "op": 4,  # MH_MIDI_OP_CC_MAP
                    "src_cc": _optional_field(raw, "src_cc", int, 1),
                    "dst_cc": _optional_field(raw, "dst_cc", int, 1),
                    "out_min": _optional_field(raw, "out_min", int, 0),
                    "out_max": _optional_field(raw, "out_max", int, 127),
                },
            )
            midi_procs.append(mp)
            node_by_id[nid] = ("midi_processor", mp)
        elif kind in ("midi_merge", "midi_inlet", "midi_outlet"):
            # A chain's MIDI port is a merge of its one cable, or of none.
            num_inputs = (
                _require_int_at_least(raw, "num_inputs", 0)
                if kind == "midi_merge"
                else int(nid in fed)
            )
            mm = _MidiMergeNode(id=nid, num_inputs=num_inputs)
            midi_merges.append(mm)
            node_by_id[nid] = ("midi_merge", mm)
        elif kind in ("device_input", "metronome", "device_output", "meter", "scope"):
            # Defaults as in the desktop app; a metronome is mono.
            default_ch = 1 if kind == "metronome" else 2
            live = _LiveOnlyAudioNode(
                id=nid, channels=_optional_int_at_least(raw, "channels", 1, default_ch)
            )
            if kind == "device_output":
                # Live-only: mutes non-finite output and clips to +-1.
                _optional_field(raw, "protect", bool, True)
            if kind == "scope" and _optional_number(raw, "window_ms", 50.0) <= 0:
                raise ProjectError(f"scope {nid!r}: window_ms must be > 0")
            if kind in ("device_input", "metronome"):
                silent_inputs.append(live)
            else:
                discarded_outputs.append(live)
            node_by_id[nid] = (kind, live)
        elif kind in (
            "gain",
            "bus",
            "audio_inlet",
            "audio_outlet",
            "pick_channel",
            "merge_channels",
            "delay",
        ):
            # A chain's audio port is a bus of its one cable, or of none.
            is_port = kind in ("audio_inlet", "audio_outlet")
            rn = _RoutingNode(id=nid, kind="bus" if is_port else kind)
            if is_port:
                rn.num_inputs = int(nid in fed)
            if kind in ("gain", "bus", "delay") or is_port:
                rn.channels = _optional_int_at_least(raw, "channels", 1, 2)
            if kind == "gain":
                rn.gain = float(_optional_number(raw, "gain", 1.0))
            if kind == "pick_channel":
                rn.in_channels = _optional_int_at_least(raw, "in_channels", 1, 2)
                rn.channel_index = _optional_int_at_least(raw, "channel_index", 0, 0)
            if kind == "merge_channels":
                rn.out_channels = _optional_int_at_least(raw, "out_channels", 1, 2)
            if kind == "delay":
                rn.samples = _require_int_at_least(raw, "samples", 0)
            routing.append(rn)
            node_by_id[nid] = (kind, rn)
        elif kind == "midi_clock":
            # Clock ticks follow the live transport; offline it sends none,
            # as in the desktop renderer.
            mc = _MidiInputNode(id=nid)
            midi_inputs.append(mc)
            node_by_id[nid] = ("midi_clock", mc)
        elif kind == "test_signal":
            # Defaults as in the desktop app.
            sig = _SignalNode(
                id=nid,
                channels=_optional_int_at_least(raw, "channels", 1, 2),
                params={
                    "type": _optional_field(raw, "type", str, "sine"),
                    "level_db": float(_optional_number(raw, "level_db", -12.0)),
                    "freq": float(_optional_number(raw, "freq", 1000.0)),
                    "f0": float(_optional_number(raw, "f0", 20.0)),
                    "f1": float(_optional_number(raw, "f1", 20000.0)),
                    "length_seconds": float(
                        _optional_number(raw, "length_seconds", 10.0)
                    ),
                    "repeat_seconds": float(
                        _optional_number(raw, "repeat_seconds", 0.0)
                    ),
                    "seed": _optional_int_at_least(raw, "seed", 0, 1),
                },
            )
            signals.append(sig)
            node_by_id[nid] = (kind, sig)
        elif kind == "sequencer":
            seq = _SequencerNode(id=nid, lanes=[_parse_sequencer(nid, raw)])
            sequencers.append(seq)
            node_by_id[nid] = ("sequencer", seq)
        elif kind == "step_sequencer":
            seq = _SequencerNode(id=nid, lanes=_parse_step_sequencer(nid, raw))
            sequencers.append(seq)
            node_by_id[nid] = ("sequencer", seq)
        else:
            raise ProjectError(f"unknown node kind {kind!r}")

    if not outputs:
        raise ProjectError(
            "project has no output nodes to render "
            "(device_output, meter and scope nodes are live-only)"
        )

    try:
        lanes = _automation.parse(doc.get("automation", []), {p.id for p in plugins})
    except ValueError as exc:
        raise ProjectError(str(exc)) from exc

    # Load input audio so we can validate sample rates and decide the
    # render duration before building the graph. numpy is loaded lazily
    # to preserve the numpy-optional invariant for users who never
    # call load_project.
    for n in inputs:
        np = _np()
        if not n.source.exists():
            raise ProjectError(f"input source not found: {n.source}")
        data, file_sr = audio_io.read_audio(n.source, as_=np.ndarray)
        if int(file_sr) != int(sr):
            if not n.resample:
                raise ProjectError(
                    f"input {n.id!r}: file sample rate {file_sr} does not "
                    f"match project sample_rate {sr} (set resample=true on "
                    f"the input to convert)"
                )
            data = audio_io.resample(
                data, int(file_sr), int(sr), quality=n.resample_quality
            )
        if data.shape[0] != n.channels:
            raise ProjectError(
                f"input {n.id!r}: file has {data.shape[0]} channels, "
                f"project declares {n.channels}"
            )
        n.audio = np.ascontiguousarray(data, dtype=np.float32)

    # Compute render length.
    if duration_seconds is not None:
        duration_frames = int(round(float(duration_seconds) * float(sr)))
    elif inputs:
        duration_frames = max(int(n.audio.shape[1]) for n in inputs)
    else:
        raise ProjectError(
            "project has no input nodes and no duration_seconds; "
            "cannot determine render length"
        )

    # Load MIDI sources (offline). A midi_input with no `source` produces
    # no events (e.g. a desktop-authored live node); that is allowed.
    for mi in midi_inputs:
        if mi.source is None:
            continue
        if not mi.source.exists():
            raise ProjectError(f"midi_input source not found: {mi.source}")
        try:
            mi.events = midi_file_to_events(str(mi.source), float(sr))
        except Exception as exc:
            raise ProjectError(
                f"midi_input {mi.id!r}: failed to read {mi.source}: {exc}"
            ) from exc

    # A failure anywhere below closes what this load opened; on success the
    # returned LoadedProject owns the instances.
    opened: list[Any] = []
    g = None
    try:
        # Open plugin instances. Descriptor-based nodes (AudioUnits, which have
        # no file path) open via Plugin.from_descriptor; path-based nodes open by
        # path.
        for pl in plugins:
            try:
                if pl.descriptor:
                    pd_xml = base64.b64decode(pl.descriptor).decode("utf-8")
                    pl.plugin = minihost.Plugin.from_descriptor(
                        pd_xml,
                        sample_rate=int(sr),
                        max_block_size=block,
                    )
                else:
                    if pl.path is None or not pl.path.exists():
                        raise ProjectError(f"plugin path not found: {pl.path}")
                    pl.plugin = minihost.Plugin(
                        str(pl.path),
                        sample_rate=int(sr),
                        max_block_size=block,
                    )
            except ProjectError:
                raise
            except Exception as exc:
                raise ProjectError(f"plugin {pl.id!r} failed to open: {exc}") from exc
            opened.append(pl.plugin)
            if pl.state_b64:
                try:
                    state = base64.b64decode(pl.state_b64, validate=True)
                except (binascii.Error, ValueError) as exc:
                    raise ProjectError(
                        f"plugin {pl.id!r}: state_b64 is not valid base64"
                    ) from exc
                try:
                    pl.plugin.set_state(state)
                except RuntimeError as exc:
                    raise ProjectError(
                        f"plugin {pl.id!r}: state rejected: {exc}"
                    ) from exc

        # Build the graph.
        g = minihost.PluginGraph(block, float(sr))
        id_to_nodeid: dict[str, int] = {}
        # Graph inputs and outputs take buffers in creation order: file
        # inputs, then silent ones; file outputs, then discarded ones.
        for inp in inputs:
            id_to_nodeid[inp.id] = g.add_input(inp.channels)
        for live in silent_inputs:
            id_to_nodeid[live.id] = g.add_input(live.channels)
        for pl in plugins:
            assert pl.plugin is not None  # opened above
            id_to_nodeid[pl.id] = g.add_plugin(pl.plugin)
            if pl.bypass:
                g.set_node_bypass(id_to_nodeid[pl.id], True)
        for mx in mixes:
            nid = g.add_mix(mx.num_inputs, mx.channels)
            for i, gv in enumerate(mx.gains):
                g.set_mix_gain(nid, i, float(gv))
            id_to_nodeid[mx.id] = nid
        for out in outputs:
            id_to_nodeid[out.id] = g.add_output(out.channels)
        for live in discarded_outputs:
            id_to_nodeid[live.id] = g.add_output(live.channels)
        for rn in routing:
            try:
                if rn.kind == "gain":
                    rid = g.add_mix(1, rn.channels)
                    g.set_mix_gain(rid, 0, rn.gain)
                elif rn.kind == "bus":
                    rid = g.add_mix(rn.num_inputs, rn.channels)
                elif rn.kind == "pick_channel":
                    rid = g.add_pick_channel(rn.in_channels, rn.channel_index)
                elif rn.kind == "delay":
                    rid = g.add_delay(rn.channels, rn.samples)
                else:
                    rid = g.add_merge_channels(rn.out_channels)
            except RuntimeError as exc:
                raise ProjectError(f"{rn.kind} {rn.id!r}: {exc}") from exc
            id_to_nodeid[rn.id] = rid
        for sig in signals:
            try:
                id_to_nodeid[sig.id] = g.add_signal(sig.channels, **sig.params)
            except (RuntimeError, ValueError) as exc:
                raise ProjectError(f"test_signal {sig.id!r}: {exc}") from exc
        for seq in sequencers:
            seq.node_id = g.add_midi_input()
            id_to_nodeid[seq.id] = seq.node_id
        for mi in midi_inputs:
            mi.node_id = g.add_midi_input()
            id_to_nodeid[mi.id] = mi.node_id
        for mp in midi_procs:
            try:
                id_to_nodeid[mp.id] = g.add_midi_processor(mp.params)
            except (RuntimeError, ValueError) as exc:
                raise ProjectError(f"node {mp.id!r}: {exc}") from exc
        for mm in midi_merges:
            id_to_nodeid[mm.id] = g.add_midi_merge(mm.num_inputs)
        for mo in midi_outputs:
            mo.node_id = g.add_midi_output()
            id_to_nodeid[mo.id] = mo.node_id

        # Nodes that take MIDI on numbered ports (only midi_merge does); MIDI
        # edges to anything else use the implicit port 0.
        midi_merge_ids = {mm.id for mm in midi_merges}

        for e in edges_raw:
            src = _require_field(e, "src", str)
            dst = _require_field(e, "dst", str)
            dst_port = _optional_field(e, "dst_port", int, 0)
            ekind = e.get("kind", "audio")
            if src not in id_to_nodeid:
                raise ProjectError(f"edge references unknown src id {src!r}")
            if dst not in id_to_nodeid:
                raise ProjectError(f"edge references unknown dst id {dst!r}")
            if ekind not in ("audio", "midi"):
                raise ProjectError(
                    f'edge kind must be "audio" or "midi", got {ekind!r}'
                )
            try:
                if ekind == "audio":
                    g.connect(id_to_nodeid[src], id_to_nodeid[dst], dst_port=dst_port)
                elif dst in midi_merge_ids:
                    g.connect_midi_port(id_to_nodeid[src], id_to_nodeid[dst], dst_port)
                else:
                    g.connect_midi(id_to_nodeid[src], id_to_nodeid[dst])
            except RuntimeError as exc:
                raise ProjectError(f"edge {src!r} -> {dst!r}: {exc}") from exc

        try:
            g.compile()
        except RuntimeError as exc:
            raise ProjectError(f"graph does not compile: {exc}") from exc

        # Automation: per plugin node, its lanes as (param, samples, values).
        plugin_by_id = {p.id: p for p in plugins}
        automation: dict[int, list[tuple[int, list[int], list[float]]]] = {}
        for i, lane in enumerate(lanes):
            try:
                param = _automation.resolve_param(
                    plugin_by_id[lane.node].plugin, lane.param
                )
            except ValueError as exc:
                raise ProjectError(f"automation[{i}] ({lane.node}): {exc}") from exc
            changes = _automation.expand(lane.points, float(sr))
            automation.setdefault(id_to_nodeid[lane.node], []).append(
                (param, [c[0] for c in changes], [c[1] for c in changes])
            )
    except BaseException:
        if g is not None:
            g.close()
        for inst in opened:
            inst.close()
        raise

    # Parse optional layout. Unknown ids are dropped silently;
    # missing-or-malformed entries become auto-layout fallbacks.
    layout: dict[str, tuple[float, float]] = {}
    raw_layout = doc.get("layout")
    if isinstance(raw_layout, dict):
        known_ids = set(node_by_id.keys())
        for nid, pos in raw_layout.items():
            if nid not in known_ids:
                continue
            if not isinstance(pos, dict):
                continue
            x = pos.get("x")
            y = pos.get("y")
            if isinstance(x, (int, float)) and isinstance(y, (int, float)):
                layout[nid] = (float(x), float(y))

    return LoadedProject(
        graph=g,
        sample_rate=int(sr),
        block_size=int(block),
        duration_frames=duration_frames,
        inputs=inputs,
        outputs=outputs,
        plugins=plugins,
        midi_inputs=midi_inputs,
        midi_outputs=midi_outputs,
        sequencers=sequencers,
        silent_inputs=silent_inputs,
        discarded_outputs=discarded_outputs,
        bpm=float(bpm),
        layout=layout,
        automation=automation,
    )


# -- save (for symmetry; useful for round-trip tests + the desktop) ---- #


def save_project(
    project_path: str | Path,
    *,
    sample_rate: int,
    block_size: int,
    duration_seconds: float | None = None,
    input_nodes: list[dict],
    output_nodes: list[dict],
    plugin_nodes: list[dict],
    mix_nodes: list[dict] | None = None,
    midi_nodes: list[dict] | None = None,
    edges: list[dict],
    layout: dict[str, tuple[float, float]] | None = None,
) -> None:
    """Write a project JSON file. Caller supplies node and edge dicts
    in the schema format (see module docstring). Atomic write via a
    .tmp file + rename.

    `midi_nodes` is a list of MIDI node dicts; unlike the other node
    lists each entry must carry its own `kind` (one of `midi_input`,
    `midi_output`, `midi_filter`, `midi_transpose`,
    `midi_velocity_curve`, `midi_merge`), since the kinds are
    heterogeneous. MIDI edges go in `edges` tagged `"kind": "midi"`.

    `layout` is the optional canvas position map (see module docstring).
    Pass `None` (default) to omit; an empty dict writes an empty
    `layout: {}` for readers that prefer the field to be present.
    """
    doc: dict[str, Any] = {
        "minihost_project_version": SCHEMA_VERSION,
        "sample_rate": int(sample_rate),
        "block_size": int(block_size),
        "nodes": [],
        "edges": list(edges),
    }
    if duration_seconds is not None:
        doc["duration_seconds"] = float(duration_seconds)

    for n in input_nodes:
        doc["nodes"].append({"kind": "input", **n})
    for n in plugin_nodes:
        doc["nodes"].append({"kind": "plugin", **n})
    for n in mix_nodes or []:
        doc["nodes"].append({"kind": "mix", **n})
    for n in midi_nodes or []:
        if "kind" not in n:
            raise ProjectError("each midi_nodes entry must include a 'kind'")
        doc["nodes"].append(dict(n))
    for n in output_nodes:
        doc["nodes"].append({"kind": "output", **n})

    if layout is not None:
        doc["layout"] = {
            nid: {"x": float(x), "y": float(y)} for nid, (x, y) in layout.items()
        }

    project_path = Path(project_path)
    tmp = project_path.with_suffix(project_path.suffix + ".tmp")
    # allow_nan=False: json writes NaN as a bare `NaN`, which is not JSON and
    # which stricter readers refuse.
    try:
        text = json.dumps(doc, indent=2, allow_nan=False)
    except ValueError as exc:
        raise ProjectError(f"cannot save a non-finite number: {exc}") from exc
    tmp.write_text(text + "\n")
    tmp.replace(project_path)


# -- renderer -------------------------------------------------------- #


def render_project(
    project_path: str | Path,
    *,
    progress_callback=None,
) -> LoadedProject:
    """Load, render, and write all output sinks. Returns the
    `LoadedProject` for inspection / further use."""
    p = load_project(project_path)
    _render_loaded(p, progress_callback=progress_callback)
    return p


def _render_loaded(p: LoadedProject, *, progress_callback=None) -> None:
    np = _np()
    block = p.block_size
    frames_total = p.duration_frames

    # Pre-allocate scratch buffers (one per input/output node).
    in_bufs: list = []
    for n in p.inputs:
        in_bufs.append(np.zeros((n.channels, block), dtype=np.float32))
    # Live-only inputs stay zero; live-only outputs are rendered and dropped.
    silent_bufs = [
        np.zeros((n.channels, block), dtype=np.float32) for n in p.silent_inputs
    ]
    out_scratch: list = [
        np.zeros((n.channels, block), dtype=np.float32) for n in p.outputs
    ]
    discard_bufs = [
        np.zeros((n.channels, block), dtype=np.float32) for n in p.discarded_outputs
    ]

    # Accumulate the whole output in memory for v1. Streaming write is
    # an optimisation for later (mh_audio_write doesn't currently
    # expose a streaming API at the Python layer).
    out_accum: list = [
        np.zeros((n.channels, frames_total), dtype=np.float32) for n in p.outputs
    ]

    # Per-input cursors into each MIDI source's (sorted) event list, so
    # staging a block is a forward walk rather than a rescan.
    midi_cursors = [0] * len(p.midi_inputs)

    frame = 0
    while frame < frames_total:
        n_frames = min(block, frames_total - frame)
        # Stage audio inputs.
        for buf, node in zip(in_bufs, p.inputs):
            avail = max(0, min(n_frames, node.audio.shape[1] - frame))
            if avail > 0:
                buf[:, :avail] = node.audio[:, frame : frame + avail]
            if avail < n_frames:
                buf[:, avail:n_frames] = 0.0
        # Stage MIDI inputs: events in [frame, frame + n_frames), rebased
        # to a block-local sample offset.
        block_end = frame + n_frames
        for ci, mi in enumerate(p.midi_inputs):
            events = mi.events
            cur = midi_cursors[ci]
            block_events: list[tuple[int, int, int, int] | tuple[int, bytes]] = []
            while cur < len(events) and events[cur][0] < block_end:
                ev = events[cur]
                block_events.append(_shift(ev, -frame))
                cur += 1
            midi_cursors[ci] = cur
            p.graph.set_midi_input_events(mi.node_id, block_events)
        # Sequencers: notes still sounding when the render ends are not
        # released, as in the desktop renderer.
        for seq in p.sequencers:
            p.graph.set_midi_input_events(
                seq.node_id,
                _sequencer.lanes_events(
                    seq.lanes, float(p.sample_rate), p.bpm, frame, block_end
                ),
            )
        # Automation changes inside this block.
        for node_id, node_lanes in p.automation.items():
            changes = _automation.block_changes(node_lanes, frame, block_end)
            if changes:
                p.graph.set_node_automation(node_id, changes)
        # Render.
        p.graph.render_block(
            in_bufs + silent_bufs, out_scratch + discard_bufs, n_frames
        )
        # Capture audio outputs.
        for accum, scratch in zip(out_accum, out_scratch):
            accum[:, frame : frame + n_frames] = scratch[:, :n_frames]
        # Drain MIDI outputs, restoring absolute sample offsets.
        for mo in p.midi_outputs:
            for ev in p.graph.get_midi_output_events(mo.node_id):
                mo.captured.append(_shift(ev, frame))
        frame += n_frames
        if progress_callback is not None:
            progress_callback(frame, frames_total)

    # Write audio sinks.
    for out_node, accum in zip(p.outputs, out_accum):
        out_node.sink.parent.mkdir(parents=True, exist_ok=True)
        audio_io.write_audio(
            str(out_node.sink), accum, p.sample_rate, bit_depth=out_node.bit_depth
        )

    # Write MIDI sinks (nodes without a sink drain and discard).
    for mo in p.midi_outputs:
        if mo.sink is None:
            continue
        mo.sink.parent.mkdir(parents=True, exist_ok=True)
        _write_midi_events(mo.sink, mo.captured, p.sample_rate)


# -- helpers ---------------------------------------------------------- #

# MIDI sinks are written at a fixed tempo/resolution. Offline captures
# carry absolute sample offsets, not the source's tempo map, so we pick a
# canonical grid (120 BPM, 480 ticks/quarter) and place events on it; the
# audible timing in samples is preserved, only the notated tempo is
# synthetic.
_MIDI_SINK_BPM = 120.0
_MIDI_SINK_TPQ = 480


def _write_midi_events(
    path: Path,
    events: list[tuple[int, int, int, int] | tuple[int, bytes]],
    sample_rate: float,
) -> None:
    """Write absolute (sample_offset, status, data1, data2) events to a
    single-track .mid file. Events are assumed sorted by offset (the
    renderer drains them in time order)."""
    mf = minihost.MidiFile()
    mf.ticks_per_quarter = _MIDI_SINK_TPQ
    # A fresh MidiFile already has track 0; write into it directly.
    track = 0
    mf.add_tempo(track, 0, _MIDI_SINK_BPM)
    ticks_per_sec = (_MIDI_SINK_BPM / 60.0) * _MIDI_SINK_TPQ
    for ev in events:
        tick = int(round((ev[0] / float(sample_rate)) * ticks_per_sec))
        if len(ev) == 2:
            mf.add_sysex(track, tick, ev[1])
            continue
        _, status, d1, d2 = ev
        hi = status & 0xF0
        ch = status & 0x0F
        if hi == 0x90 and d2 > 0:
            mf.add_note_on(track, tick, ch, d1, d2)
        elif hi == 0x90:  # note-on with velocity 0 is a note-off
            mf.add_note_off(track, tick, ch, d1, 0)
        elif hi == 0x80:
            mf.add_note_off(track, tick, ch, d1, d2)
        elif hi == 0xB0:
            mf.add_control_change(track, tick, ch, d1, d2)
        elif hi == 0xC0:
            mf.add_program_change(track, tick, ch, d1)
        elif hi == 0xE0:
            mf.add_pitch_bend(track, tick, ch, d1 | (d2 << 7))
        # Other message classes (channel pressure, ...) are not
        # represented by the MidiFile writer and are dropped.
    mf.save(str(path))


def _resolve(project_dir: Path, value: str) -> Path:
    """Resolve a path from a project file against the project's directory.

    Every path in a project is relative to the file that names it, so a
    project renders the same from any working directory. An absolute path is
    returned as given.
    """
    return (project_dir / value).resolve()


def _optional_int_at_least(d: dict, key: str, minimum: int, default: int) -> int:
    if key not in d:
        return default
    return _require_int_at_least(d, key, minimum)


def _optional_number(d: dict, key: str, default: float) -> float:
    val = _optional_field(d, key, (int, float), default)
    if not math.isfinite(val):
        raise ProjectError(f"field {key!r} must be finite, got {val}")
    return val


def _parse_sequencer(nid: str, raw: dict) -> _sequencer.SequencerParams:
    """Read a sequencer node's settings. libminihost clamps them."""
    p = _sequencer.SequencerParams()
    p.steps = _optional_field(raw, "steps", int, p.steps)
    p.rate = float(_optional_number(raw, "rate", p.rate))
    p.root = _optional_field(raw, "root", int, p.root)
    p.octaves = _optional_field(raw, "octaves", int, p.octaves)
    p.density = float(_optional_number(raw, "density", p.density))
    p.gate = float(_optional_number(raw, "gate", p.gate))
    p.vel_min = _optional_field(raw, "velocity_min", int, p.vel_min)
    p.vel_max = _optional_field(raw, "velocity_max", int, p.vel_max)
    p.mutate = float(_optional_number(raw, "mutate", p.mutate))
    p.seed = _sequencer.seed_from_json(_optional_number(raw, "seed", p.seed))
    p.channel = _optional_field(raw, "channel", int, p.channel)
    p.hits = _optional_field(raw, "hits", int, p.hits)
    p.rotate = _optional_field(raw, "rotate", int, p.rotate)
    p.note = _optional_field(raw, "note", int, p.note)
    for key, names in (
        ("scale", _sequencer.SCALES),
        ("rhythm", _sequencer.RHYTHMS),
        ("pitch", _sequencer.PITCHES),
    ):
        value = _optional_field(raw, key, str, getattr(p, key))
        if value not in names:
            raise ProjectError(
                f"sequencer {nid!r}: unknown {key} {value!r} "
                f"(one of {', '.join(names)})"
            )
        setattr(p, key, value)
    if "cells" in raw:
        try:
            p.cells = _sequencer.cells_from_json(_require_field(raw, "cells", str))
        except ValueError as exc:
            raise ProjectError(f"sequencer {nid!r}: {exc}") from exc
    for key in ("cell_velocity", "cell_note"):
        values = _optional_field(raw, key, list, [])
        if len(values) > _sequencer.MAX_STEPS or not all(
            type(v) is int and 0 <= v <= 127 for v in values
        ):
            raise ProjectError(
                f"sequencer {nid!r}: {key} must be up to "
                f"{_sequencer.MAX_STEPS} integers in 0-127"
            )
        setattr(p, key, values)
    for key in ("mute", "solo"):
        value = raw.get(key, False)
        if type(value) is not bool:
            raise ProjectError(f"sequencer {nid!r}: {key} must be true or false")
        setattr(p, key, value)
    return p


MAX_LANES = 16


def _parse_step_sequencer(nid: str, raw: dict) -> list[_sequencer.SequencerParams]:
    """Read a step_sequencer's lanes; each takes the node's channel."""
    channel = _optional_field(raw, "channel", int, 1)
    lanes = _require_field(raw, "lanes", list)
    if not 1 <= len(lanes) <= MAX_LANES:
        raise ProjectError(f"step_sequencer {nid!r}: needs 1-{MAX_LANES} lanes")
    out = []
    for k, lane in enumerate(lanes):
        where = f"{nid} lane {k}"
        if not isinstance(lane, dict):
            raise ProjectError(f"step_sequencer {where!r}: a lane is an object")
        if "channel" in lane:
            raise ProjectError(
                f"step_sequencer {where!r}: channel is set on the node, not a lane"
            )
        _optional_field(lane, "name", str, "")
        p = _parse_sequencer(where, lane)
        p.channel = channel
        out.append(p)
    return out


def _require_int_at_least(d: dict, key: str, minimum: int) -> int:
    val = _require_field(d, key, int)
    if val < minimum:
        raise ProjectError(f"field {key!r} must be >= {minimum}, got {val}")
    return val


def _optional_field(d: dict, key: str, expected_type, default: Any) -> Any:
    """Like `_require_field`, but returns `default` when `key` is absent."""
    if key not in d:
        return default
    return _require_field(d, key, expected_type)


def _check_output_format(node: _OutputNode) -> None:
    """Reject a sink `audio_io.write_audio` would refuse, before rendering."""
    ext = node.sink.suffix.lower()
    if ext not in audio_io._WRITE_EXTENSIONS:
        raise ProjectError(f"output {node.id!r}: unsupported sink format {ext!r}")
    if node.bit_depth not in audio_io._VALID_BIT_DEPTHS:
        raise ProjectError(
            f"output {node.id!r}: bit_depth must be 16, 24, or 32, got {node.bit_depth}"
        )
    if ext == ".flac" and node.bit_depth == 32:
        raise ProjectError(f"output {node.id!r}: FLAC does not support 32-bit")


def _require_field(d: dict, key: str, expected_type) -> Any:
    if not isinstance(d, dict) or key not in d:
        raise ProjectError(f"missing required field {key!r}")
    val = d[key]
    # bool is an int subclass; `"block_size": true` was accepted as 1.
    wants = expected_type if isinstance(expected_type, tuple) else (expected_type,)
    if isinstance(val, bool) and bool not in wants:
        raise ProjectError(
            f"field {key!r} has wrong type (expected {expected_type}, got bool)"
        )
    if expected_type is not None and not isinstance(val, expected_type):
        raise ProjectError(
            f"field {key!r} has wrong type "
            f"(expected {expected_type}, got {type(val).__name__})"
        )
    return val
