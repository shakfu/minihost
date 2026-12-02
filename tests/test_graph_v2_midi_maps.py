"""Tests for the MIDI processor ops CHANNEL_MAP and CC_MAP in PluginGraph.

Both reach the C graph through mh_graph_add_midi_processor_ex; see
docs/dev/new_nodes.md.
"""

from __future__ import annotations

import numpy as np
import pytest

import minihost

OP_CHANNEL_MAP = 3
OP_CC_MAP = 4


def _run(params, events, set_params=None):
    """MIDI input -> processor -> MIDI output over one block; returns the
    drained events. `set_params` replaces the params before rendering."""
    F = 8
    g = minihost.PluginGraph(F, 48000.0)
    a_in = g.add_input(1)
    a_out = g.add_output(1)
    g.connect(a_in, a_out)
    mi = g.add_midi_input()
    proc = g.add_midi_processor(params)
    mo = g.add_midi_output()
    g.connect_midi(mi, proc)
    g.connect_midi(proc, mo)
    g.compile()
    if set_params is not None:
        g.set_midi_processor_params(proc, set_params)
    g.set_midi_input_events(mi, events)
    g.render_block(
        [np.zeros((1, F), dtype=np.float32)], [np.zeros((1, F), dtype=np.float32)], F
    )
    return g.get_midi_output_events(mo)


def test_channel_map_moves_and_drops_channels():
    cmap = list(range(16))
    cmap[0] = 9  # channel 1 -> 10
    cmap[2] = -1  # channel 3 dropped
    events = [
        (0, 0x90, 60, 100),  # ch 0 note on -> ch 9
        (1, 0xB0, 7, 80),  # ch 0 CC -> ch 9
        (2, 0x92, 62, 90),  # ch 2 dropped
        (3, 0x81, 61, 0),  # ch 1 unchanged
        (4, 0xF8, 0, 0),  # clock passes through
        (5, 0xE0, 0, 64),  # ch 0 pitch bend -> ch 9
    ]
    assert _run({"op": OP_CHANNEL_MAP, "channel_map": cmap}, events) == [
        (0, 0x99, 60, 100),
        (1, 0xB9, 7, 80),
        (3, 0x81, 61, 0),
        (4, 0xF8, 0, 0),
        (5, 0xE9, 0, 64),
    ]


def test_channel_map_default_is_identity():
    events = [(0, 0x95, 60, 100), (1, 0x8F, 60, 0)]
    assert _run({"op": OP_CHANNEL_MAP}, events) == events


def test_cc_map_renumbers_and_scales():
    params = {"op": OP_CC_MAP, "src_cc": 1, "dst_cc": 74, "out_min": 20, "out_max": 100}
    events = [
        (0, 0xB0, 1, 0),
        (1, 0xB3, 1, 127),  # any channel
        (2, 0xB0, 1, 64),
        (3, 0xB0, 7, 64),  # another CC passes unchanged
        (4, 0x90, 1, 64),  # a note with data1 == src_cc is not a CC
    ]
    # 20 + 80 * 64 / 127 = 60.31 -> 60
    assert _run(params, events) == [
        (0, 0xB0, 74, 20),
        (1, 0xB3, 74, 100),
        (2, 0xB0, 74, 60),
        (3, 0xB0, 7, 64),
        (4, 0x90, 1, 64),
    ]


def test_cc_map_inverts_when_min_exceeds_max():
    params = {"op": OP_CC_MAP, "src_cc": 1, "dst_cc": 1, "out_min": 127, "out_max": 0}
    out = _run(params, [(0, 0xB0, 1, 0), (1, 0xB0, 1, 127), (2, 0xB0, 1, 32)])
    assert [e[3] for e in out] == [127, 0, 95]


def test_set_params_switches_to_a_new_op():
    params = {"op": 0}  # filter, pass-through
    cmap = [1] * 16
    out = _run(
        params,
        [(0, 0x90, 60, 100)],
        set_params={"op": OP_CHANNEL_MAP, "channel_map": cmap},
    )
    assert out == [(0, 0x91, 60, 100)]


@pytest.mark.parametrize(
    "params, match",
    [
        ({"op": OP_CHANNEL_MAP, "channel_map": [0] * 15}, "16"),
        ({"op": OP_CHANNEL_MAP, "channel_map": [16] + [0] * 15}, "channel_map"),
        ({"op": OP_CHANNEL_MAP, "channel_map": [-2] + [0] * 15}, "channel_map"),
        ({"op": OP_CC_MAP, "src_cc": 128}, "src_cc"),
        ({"op": OP_CC_MAP, "out_max": -1}, "out_max"),
        ({"op": 5}, "MH_MidiOp"),
    ],
)
def test_bad_params_are_rejected(params, match):
    g = minihost.PluginGraph(8, 48000.0)
    with pytest.raises((RuntimeError, ValueError), match=match):
        g.add_midi_processor(params)
