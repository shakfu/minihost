"""SysEx through every processing path, against the deterministic fixture.

``MinihostTestFx`` passes MIDI through byte for byte, so each test sends
SysEx in and expects the same bytes, at the same offsets, back out. A SysEx
event is ``(sample_offset, bytes)``: the complete message, 0xF0 to 0xF7.
"""

from __future__ import annotations

import os
import platform

import pytest

import minihost

from cli_helpers import find_test_clap, find_test_plugin

np = pytest.importorskip("numpy")

FX = find_test_plugin("MinihostTestFx", "MINIHOST_TEST_PLUGIN_FX")
CLAP_FX = find_test_clap("MinihostTestFx", "MINIHOST_TEST_CLAP_FX")

requires_fx = pytest.mark.skipif(
    not FX or not os.path.exists(FX),
    reason="MinihostTestFx not built; set MINIHOST_TEST_PLUGIN_FX or build "
    "with -DMINIHOST_BUILD_TEST_PLUGIN=ON",
)

SR = 48000.0
BLOCK = 512
P_GAIN = 0


def sysex(length: int, seed: int = 0) -> bytes:
    """A valid message of ``length`` bytes whose body depends on ``seed``."""
    body = bytes((seed + i) & 0x7F for i in range(length - 2))
    return b"\xf0" + body + b"\xf7"


def silence(channels: int = 2) -> np.ndarray:
    return np.zeros((channels, BLOCK), dtype=np.float32)


def as_tuples(events):
    return [tuple(e) for e in events]


@pytest.fixture
def fx():
    plugin = minihost.Plugin(FX, sample_rate=SR, max_block_size=BLOCK)
    yield plugin
    plugin.close()


# ---------------------------------------------------------------- plugin --


@requires_fx
@pytest.mark.parametrize("length", [3, 163, 4104, 65535])
def test_sysex_round_trips_byte_identical(fx, length):
    # 163 and 4104 bytes are a DX7 single voice and 32-voice bank; 65535 is
    # the largest message JUCE's MidiBuffer holds.
    sent = [(7, sysex(length, seed=length))]
    got = fx.process_midi(silence(), silence(), sent)
    assert as_tuples(got) == sent


@requires_fx
def test_sysex_keeps_its_place_among_short_messages(fx):
    # The CC gets its own offset: a VST3 receives controllers as parameter
    # changes, ahead of same-offset events.
    sent = [
        (0, 0x90, 60, 100),
        (0, sysex(10, 1)),
        (0, 0xC0, 5, 0),
        (4, sysex(20, 2)),
        (5, 0xB0, 7, 99),
    ]
    got = fx.process_midi(silence(), silence(), sent)
    assert as_tuples(got) == sent


@requires_fx
def test_input_larger_than_the_default_pool_fits(fx):
    # 2 x 60000 bytes is past the binding's 64 KiB default, in and out.
    sent = [(0, sysex(60000, 1)), (1, sysex(60000, 2))]
    got = fx.process_midi(silence(), silence(), sent)
    assert as_tuples(got) == sent


@requires_fx
def test_sysex_survives_an_automation_split(fx):
    # The change at 100 splits the block into chunks; each message must
    # land in its own chunk at its own offset.
    sent = [(50, sysex(30, 1)), (300, sysex(40, 2))]
    got = fx.process_auto(silence(), silence(), sent, [(100, P_GAIN, 0.5)])
    assert as_tuples(got) == sent


@requires_fx
def test_sysex_with_sidechain():
    plugin = minihost.Plugin(
        FX, sample_rate=SR, max_block_size=BLOCK, sidechain_channels=2
    )
    try:
        sent = [(3, sysex(200, 4))]
        got = plugin.process_sidechain_midi(silence(), silence(), silence(), sent)
        assert as_tuples(got) == sent
    finally:
        plugin.close()


@requires_fx
def test_each_call_starts_a_fresh_pool(fx):
    # The pool is cleared per call, so 300 calls of 256 messages never fill it.
    sent = [(i % BLOCK, sysex(8, i)) for i in range(256)]
    sent.sort(key=lambda e: e[0])
    for _ in range(300):
        got = fx.process_midi(silence(), silence(), sent)
    assert as_tuples(got) == sent


# ---------------------------------------------------------- validation --


@requires_fx
@pytest.mark.parametrize(
    "event, message",
    [
        ((0, 0xF0, 1, 2), "SysEx event is"),
        ((0, b"\xf0\x01\x02"), "0xF7"),
        ((0, b"\x01\x02\xf7"), "0xF0"),
        ((0, b"\xf0\x90\xf7"), "below 0x80"),
        ((0, 5), "bytes-like"),
        ((0, "\xf0\xf7"), "bytes-like"),
        ((-1, b"\xf0\xf7"), "sample_offset"),
    ],
)
def test_malformed_sysex_is_rejected(fx, event, message):
    with pytest.raises((ValueError, TypeError), match=message):
        fx.process_midi(silence(), silence(), [event])


@requires_fx
def test_bytearray_and_memoryview_are_accepted(fx):
    data = sysex(12, 3)
    got = fx.process_midi(
        silence(), silence(), [(0, bytearray(data)), (1, memoryview(data))]
    )
    assert as_tuples(got) == [(0, data), (1, data)]


def test_python_validation_accepts_sysex_tuples():
    from minihost.process import _check_midi_event

    _check_midi_event((0, b"\xf0\xf7"))
    with pytest.raises(ValueError):
        _check_midi_event((-1, b"\xf0\xf7"))
    with pytest.raises(ValueError):
        _check_midi_event((0, "not bytes"))


# ------------------------------------------------- chain, bus and graph --


@requires_fx
def test_chain_passes_sysex_between_plugins():
    a = minihost.Plugin(FX, sample_rate=SR, max_block_size=BLOCK)
    b = minihost.Plugin(FX, sample_rate=SR, max_block_size=BLOCK)
    try:
        with minihost.PluginChain([a, b]) as chain:
            sent = [(0, 0x90, 60, 1), (2, sysex(4104, 5)), (9, sysex(3, 6))]
            assert as_tuples(chain.process_midi(silence(), silence(), sent)) == sent
            got = chain.process_auto(silence(), silence(), sent, [(5, 1, P_GAIN, 0.5)])
            assert as_tuples(got) == sent
    finally:
        a.close()
        b.close()


@requires_fx
def test_plugin_in_a_chain_still_processes_sysex_alone():
    # The chain's pool and the plugin's own are separate; each call
    # attaches its own.
    a = minihost.Plugin(FX, sample_rate=SR, max_block_size=BLOCK)
    try:
        with minihost.PluginChain([a]) as chain:
            sent = [(0, sysex(50, 1))]
            assert as_tuples(chain.process_midi(silence(), silence(), sent)) == sent
            assert as_tuples(a.process_midi(silence(), silence(), sent)) == sent
    finally:
        a.close()


@requires_fx
def test_bus_merges_sysex_from_its_branches():
    a = minihost.Plugin(FX, sample_rate=SR, max_block_size=BLOCK)
    b = minihost.Plugin(FX, sample_rate=SR, max_block_size=BLOCK)
    try:
        with (
            minihost.PluginChain([a]) as ca,
            minihost.PluginChain([b]) as cb,
            minihost.PluginBus(2, 2, max_block_size=BLOCK, sample_rate=SR) as bus,
        ):
            bus.add_branch(ca)
            bus.add_branch(cb)
            msg = sysex(100, 7)
            got, overflow = bus.process_midi(silence(), silence(), [(3, msg)])
            # Each branch echoes the message; the merge keeps branch order.
            assert as_tuples(got) == [(3, msg), (3, msg)]
            assert not overflow
    finally:
        a.close()
        b.close()


def _graph_with(plugin):
    """MIDI input -> transpose -> fx -> MIDI output, audio in -> fx -> out."""
    g = minihost.PluginGraph(BLOCK, SR)
    a_in = g.add_input(2)
    node = g.add_plugin(plugin)
    a_out = g.add_output(2)
    g.connect(a_in, node)
    g.connect(node, a_out)
    mi = g.add_midi_input()
    proc = g.add_midi_processor(dict(op=1, transpose_semitones=12))
    mo = g.add_midi_output()
    g.connect_midi(mi, proc)
    g.connect_midi(proc, node)
    g.connect_midi(node, mo)
    g.compile()
    return g, mi, mo


@requires_fx
def test_graph_carries_sysex_through_a_midi_processor(fx):
    g, mi, mo = _graph_with(fx)
    msg = sysex(4104, 9)
    g.set_midi_input_events(mi, [(1, 0x90, 60, 100), (1, msg)])
    g.render_block([silence()], [silence()], BLOCK)
    # The note is transposed; the SysEx passes the processor untouched.
    assert as_tuples(g.get_midi_output_events(mo)) == [(1, 0x90, 72, 100), (1, msg)]


@requires_fx
def test_graph_pool_is_cleared_between_blocks(fx):
    g, mi, mo = _graph_with(fx)
    for i in range(300):
        msg = sysex(1000, i)
        g.set_midi_input_events(mi, [(0, msg)])
        g.render_block([silence()], [silence()], BLOCK)
        assert as_tuples(g.get_midi_output_events(mo)) == [(0, msg)]
    # A render with nothing staged emits nothing.
    g.render_block([silence()], [silence()], BLOCK)
    assert g.get_midi_output_events(mo) == []


# ------------------------------------------------------------------ CLAP --


@pytest.mark.skipif(
    not CLAP_FX or not os.path.exists(CLAP_FX), reason="CLAP MinihostTestFx not built"
)
def test_clap_round_trips_sysex():
    plugin = minihost.Plugin(CLAP_FX, sample_rate=SR, max_block_size=BLOCK)
    try:
        sent = [(0, 0x90, 60, 100), (5, sysex(4104, 2))]
        got = plugin.process_midi(silence(), silence(), sent)
        assert as_tuples(got) == sent
    finally:
        plugin.close()


# CoreAudio lists an AU only once it is installed; see test_thread_affinity.
AU_FX = os.environ.get("MINIHOST_TEST_AU_FX")


@pytest.mark.skipif(
    platform.system() != "Darwin" or not AU_FX,
    reason="MinihostTestFx AU not installed; set MINIHOST_TEST_AU_FX",
)
def test_au_round_trips_sysex():
    # JUCE passes SysEx to an AU through MusicDeviceSysEx, which has no
    # sample offset, and places all AU output at offset 0.
    msg = sysex(163, 5)
    plugin = minihost.Plugin(AU_FX, sample_rate=SR, max_block_size=BLOCK)
    try:
        got = plugin.process_midi(silence(), silence(), [(0, 0x90, 60, 100), (0, msg)])
        assert [tuple(e) for e in got if len(e) == 2] == [(0, msg)]
    finally:
        plugin.close()


# ------------------------------------------------------------- MIDI files --


def test_midi_file_round_trips_sysex(tmp_path):
    msg = sysex(163, 4)
    mf = minihost.MidiFile()
    mf.ticks_per_quarter = 480
    mf.add_tempo(0, 0, 120.0)
    mf.add_note_on(0, 0, 0, 60, 100)
    mf.add_sysex(0, 480, msg)
    path = tmp_path / "sysex.mid"
    assert mf.save(str(path))

    loaded = minihost.MidiFile()
    assert loaded.load(str(path))
    found = [e for e in loaded.get_events(0) if e["type"] == "sysex"]
    assert [(e["tick"], e["data"]) for e in found] == [(480, msg)]

    # 480 ticks at 120 bpm is 0.5 s.
    events = minihost.midi_file_to_events(str(path), SR)
    assert (int(SR * 0.5), msg) in events


@pytest.mark.parametrize("data", [b"\xf0\x01", b"\x01\xf7", b"\xf0\x80\xf7"])
def test_midi_file_rejects_malformed_sysex(data):
    mf = minihost.MidiFile()
    with pytest.raises(ValueError):
        mf.add_sysex(0, 0, data)


def test_block_slicer_rebases_sysex_offsets():
    from minihost.process import _slice_block_events

    msg = sysex(30, 1)
    events = [(10, 0x90, 60, 1), (BLOCK + 10, msg)]
    first, idx = _slice_block_events(events, 0, 0, BLOCK)
    second, _ = _slice_block_events(events, idx, BLOCK, 2 * BLOCK)
    assert first == [(10, 0x90, 60, 1)]
    assert second == [(10, msg)]
