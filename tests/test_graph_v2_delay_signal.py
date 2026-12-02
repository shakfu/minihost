"""Tests for the `delay` and `signal` nodes of minihost.PluginGraph.

No plugin is needed: inputs, mixes and outputs give exact expected values.
Design: docs/dev/new_nodes.md.
"""

from __future__ import annotations

import math

import numpy as np
import pytest

import minihost

SR = 48000.0


def _render(g, inputs, outputs, frames, block):
    """Render `frames` frames in blocks of `block`. `inputs` are (ch, frames)
    arrays, one per input node; returns one (ch, frames) array per output
    channel count in `outputs`."""
    outs = [np.zeros((ch, frames), dtype=np.float32) for ch in outputs]
    for start in range(0, frames, block):
        n = min(block, frames - start)
        ins = [np.ascontiguousarray(x[:, start : start + n]) for x in inputs]
        bufs = [np.zeros((ch, n), dtype=np.float32) for ch in outputs]
        g.render_block(ins, bufs, n)
        for o, b in zip(outs, bufs):
            o[:, start : start + n] = b
    return outs


def _impulse(frames, ch=1, at=0):
    x = np.zeros((ch, frames), dtype=np.float32)
    x[:, at] = 1.0
    return x


# -------------------------------------------------------------------- #
# delay                                                                 #
# -------------------------------------------------------------------- #


@pytest.mark.parametrize("samples", [0, 1, 10, 63, 64, 100, 1000])
def test_delay_shifts_input(samples):
    g = minihost.PluginGraph(64, SR)
    i = g.add_input(2)
    d = g.add_delay(2, samples)
    o = g.add_output(2)
    g.connect(i, d)
    g.connect(d, o)
    g.compile()
    x = np.random.default_rng(1).uniform(-1, 1, (2, 2048)).astype(np.float32)
    (y,) = _render(g, [x], [2], 2048, 64)
    expect = np.zeros_like(x)
    expect[:, samples:] = x[:, : 2048 - samples]
    np.testing.assert_array_equal(y, expect)


def test_delay_does_not_depend_on_block_size():
    def run(block):
        g = minihost.PluginGraph(128, SR)
        i = g.add_input(1)
        d = g.add_delay(1, 200)
        o = g.add_output(1)
        g.connect(i, d)
        g.connect(d, o)
        g.compile()
        x = np.random.default_rng(2).uniform(-1, 1, (1, 3000)).astype(np.float32)
        return _render(g, [x], [1], 3000, block)[0]

    np.testing.assert_array_equal(run(128), run(37))


def _feedback_graph(block, samples, fb_gain):
    # in -> mix[0]; delay -> mix[1] (gain fb_gain); mix -> delay; mix -> out
    g = minihost.PluginGraph(block, SR)
    i = g.add_input(1)
    m = g.add_mix(2, 1)
    d = g.add_delay(1, samples)
    o = g.add_output(1)
    g.connect(i, m, dst_port=0)
    g.connect(d, m, dst_port=1)
    g.set_mix_gain(m, 1, fb_gain)
    g.connect(m, d)
    g.connect(m, o)
    g.compile()
    return g


def test_feedback_loop_through_delay_echoes():
    g = _feedback_graph(64, 100, 0.5)
    (y,) = _render(g, [_impulse(512)], [1], 512, 64)
    expect = np.zeros(512, dtype=np.float32)
    for k in range(6):
        expect[k * 100] = 0.5**k
    np.testing.assert_array_equal(y[0], expect)


def test_feedback_delay_may_equal_block_size():
    g = _feedback_graph(64, 64, 0.5)
    (y,) = _render(g, [_impulse(256)], [1], 256, 64)
    np.testing.assert_array_equal(y[0, [0, 64, 128, 192]], [1.0, 0.5, 0.25, 0.125])
    assert np.count_nonzero(y) == 4


def test_feedback_with_shorter_blocks_than_max():
    # A short last block (or a live callback) renders fewer frames than
    # max_block_size; the loop still lines up.
    g = _feedback_graph(64, 64, 0.5)
    (y,) = _render(g, [_impulse(256)], [1], 256, 48)
    np.testing.assert_array_equal(y[0, [0, 64, 128, 192]], [1.0, 0.5, 0.25, 0.125])
    assert np.count_nonzero(y) == 4


def test_cycle_without_delay_names_the_fix():
    g = minihost.PluginGraph(64, SR)
    i = g.add_input(1)
    a = g.add_mix(2, 1)
    b = g.add_mix(1, 1)
    o = g.add_output(1)
    g.connect(i, a, dst_port=0)
    g.connect(b, a, dst_port=1)
    g.connect(a, b)
    g.connect(a, o)
    with pytest.raises(RuntimeError, match="delay of at least 64 samples"):
        g.compile()


def test_cycle_through_a_short_delay_is_rejected():
    with pytest.raises(RuntimeError, match="cycle"):
        _feedback_graph(64, 63, 0.5)


def test_delay_is_not_latency():
    # Dry and delayed paths meet at a mix. The delay is intentional, so
    # latency compensation must not delay the dry path to match it.
    g = minihost.PluginGraph(64, SR)
    i = g.add_input(1)
    d = g.add_delay(1, 30)
    m = g.add_mix(2, 1)
    o = g.add_output(1)
    g.connect(i, d)
    g.connect(i, m, dst_port=0)
    g.connect(d, m, dst_port=1)
    g.connect(m, o)
    g.compile()
    (y,) = _render(g, [_impulse(128)], [1], 128, 64)
    assert np.flatnonzero(y[0]).tolist() == [0, 30]


@pytest.mark.parametrize("bad", [np.nan, np.inf, -np.inf, 1e-40])
def test_delay_flushes_non_finite_and_denormal_input(bad):
    g = minihost.PluginGraph(64, SR)
    i = g.add_input(1)
    d = g.add_delay(1, 5)
    o = g.add_output(1)
    g.connect(i, d)
    g.connect(d, o)
    g.compile()
    x = np.full((1, 64), 0.25, dtype=np.float32)
    x[0, 3] = bad
    (y,) = _render(g, [x], [1], 64, 64)
    assert y[0, 8] == 0.0
    assert y[0, 7] == 0.25


@pytest.mark.parametrize(
    "channels, samples, match",
    [
        (0, 10, "channels must be positive"),
        (2, -1, "samples must be in"),
        (2, (1 << 20) + 1, "samples must be in"),
    ],
)
def test_delay_rejects_bad_args(channels, samples, match):
    g = minihost.PluginGraph(64, SR)
    with pytest.raises(RuntimeError, match=match):
        g.add_delay(channels, samples)


# -------------------------------------------------------------------- #
# signal                                                                #
# -------------------------------------------------------------------- #


def _signal(frames, block=64, max_block=64, channels=1, **kw):
    g = minihost.PluginGraph(max_block, SR)
    s = g.add_signal(channels, **kw)
    o = g.add_output(channels)
    g.connect(s, o)
    g.compile()
    return _render(g, [], [channels], frames, block)[0]


def test_impulse_once_at_level():
    y = _signal(300, type="impulse", level_db=-6.0)
    amp = np.float32(10 ** (-6.0 / 20))
    assert y[0, 0] == amp
    assert np.count_nonzero(y) == 1


def test_impulse_repeats():
    y = _signal(1000, type="impulse", level_db=0.0, repeat_seconds=200 / SR)
    assert np.flatnonzero(y[0]).tolist() == [0, 200, 400, 600, 800]


def test_sine_matches_formula():
    y = _signal(4800, type="sine", freq=997.0, level_db=-3.0)
    t = np.arange(4800)
    expect = 10 ** (-3.0 / 20) * np.sin(2 * np.pi * 997.0 * t / SR)
    np.testing.assert_allclose(y[0], expect, atol=1e-6)


def test_sweep_starts_at_zero_and_ends_after_length():
    y = _signal(
        48000, type="sweep", f0=20.0, f1=20000.0, length_seconds=0.5, level_db=0.0
    )
    assert y[0, 0] == 0.0
    assert np.abs(y[0, :24000]).max() > 0.9
    assert not y[0, 24000:].any()


def test_sweep_matches_formula():
    t0, f0, f1 = 0.25, 50.0, 5000.0
    y = _signal(12000, type="sweep", f0=f0, f1=f1, length_seconds=t0, level_db=0.0)
    L = t0 / math.log(f1 / f0)
    t = np.arange(12000) / SR
    expect = np.sin(2 * np.pi * f0 * L * (np.exp(t / L) - 1))
    np.testing.assert_allclose(y[0], expect, atol=1e-5)


def test_noise_is_bounded_and_seeded():
    a = _signal(4096, type="noise", level_db=-6.0, seed=7)
    b = _signal(4096, type="noise", level_db=-6.0, seed=7)
    c = _signal(4096, type="noise", level_db=-6.0, seed=8)
    np.testing.assert_array_equal(a, b)
    assert not np.array_equal(a, c)
    amp = 10 ** (-6.0 / 20)
    assert np.abs(a).max() <= amp
    assert np.abs(a).max() > 0.9 * amp
    assert abs(float(a.mean())) < 0.05


def test_noise_repeat_restarts_the_sequence():
    y = _signal(600, type="noise", seed=3, repeat_seconds=200 / SR)
    np.testing.assert_array_equal(y[0, :200], y[0, 200:400])


def test_all_channels_identical():
    y = _signal(512, channels=3, type="noise", seed=5)
    np.testing.assert_array_equal(y[0], y[1])
    np.testing.assert_array_equal(y[0], y[2])


@pytest.mark.parametrize(
    "kw",
    [
        {"type": "sine", "freq": 440.0},
        {"type": "noise", "seed": 11},
        {"type": "sweep", "length_seconds": 0.05},
        {"type": "impulse", "repeat_seconds": 0.002},
    ],
)
def test_signal_does_not_depend_on_block_size(kw):
    a = _signal(5000, block=128, max_block=128, **kw)
    b = _signal(5000, block=41, max_block=128, **kw)
    np.testing.assert_array_equal(a, b)


@pytest.mark.parametrize(
    "kw, match",
    [
        ({"type": "chirp"}, "type"),
        ({"type": "sine", "level_db": 0.5}, "level_db"),
        ({"type": "sine", "level_db": math.nan}, "level_db"),
        ({"type": "sine", "freq": 0.0}, "freq"),
        ({"type": "sine", "freq": 24001.0}, "freq"),
        ({"type": "sweep", "f0": 100.0, "f1": 100.0}, "f0 and f1"),
        ({"type": "sweep", "f1": 30000.0}, "f1"),
        ({"type": "sweep", "length_seconds": 0.0}, "length_seconds"),
        ({"type": "impulse", "repeat_seconds": -1.0}, "repeat_seconds"),
        ({"type": "noise", "seed": -1}, "seed"),
    ],
)
def test_signal_rejects_bad_params(kw, match):
    g = minihost.PluginGraph(64, SR)
    with pytest.raises((RuntimeError, ValueError), match=match):
        g.add_signal(1, **kw)


def test_cannot_connect_into_signal():
    g = minihost.PluginGraph(64, SR)
    i = g.add_input(1)
    s = g.add_signal(1, type="sine")
    with pytest.raises(RuntimeError, match="cannot connect into a signal"):
        g.connect(i, s)


def test_signal_feeds_feedback_delay():
    # A source with no input file drives a feedback loop.
    g = minihost.PluginGraph(64, SR)
    s = g.add_signal(1, type="impulse", level_db=0.0)
    m = g.add_mix(2, 1)
    d = g.add_delay(1, 100)
    o = g.add_output(1)
    g.connect(s, m, dst_port=0)
    g.connect(d, m, dst_port=1)
    g.set_mix_gain(m, 1, 0.5)
    g.connect(m, d)
    g.connect(m, o)
    g.compile()
    (y,) = _render(g, [], [1], 400, 64)
    assert np.flatnonzero(y[0]).tolist() == [0, 100, 200, 300]
