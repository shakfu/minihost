"""The sequencer note generator in libminihost (`mh_sequencer_events`).

The desktop app calls the same function; test_desktop_sequencer.py and
test_project_desktop_kinds.py cover that side.
"""

from __future__ import annotations

import itertools
import math

import pytest

from minihost import _sequencer
from minihost._sequencer import SequencerParams

import _sequencer_ref as ref

SR = 48000


def _ons(events):
    return [e for e in events if e[1] & 0xF0 == 0x90]


def _step_ons(p: SequencerParams, loops: int = 1) -> list[int]:
    """Indices of the steps that play, over `loops` passes, at 120 BPM."""
    step = p.rate * 60.0 * SR / 120.0
    ev = _sequencer.events(p, SR, 120.0, 0, round(loops * p.steps * step))
    return [round(at / step) for at, _, _, _ in _ons(ev)]


def _params_sweep():
    # Short rates, full and tiny gates, mutation and extreme velocities
    # exercise the rounding and hashing paths.
    for seed, (rate, gate, mutate, scale, octaves) in zip(
        (1, 42, 99, 12345, 4000000000, 7),
        (
            (0.25, 0.5, 0.0, "minor", 2),
            (1.0 / 6.0, 1.0, 0.3, "dorian", 3),
            (1.0 / 3.0, 0.01, 0.5, "chromatic", 4),
            (1.0 / 16.0, 0.75, 1.0, "major_pentatonic", 1),
            (4.0, 0.5, 0.1, "minor_pentatonic", 2),
            (0.125, 0.33, 0.0, "major", 2),
        ),
    ):
        yield SequencerParams(
            steps=1 + seed % 64,
            rate=rate,
            gate=gate,
            mutate=mutate,
            scale=scale,
            octaves=octaves,
            root=30 + seed % 60,
            density=0.3 + (seed % 7) / 10,
            vel_min=1 + seed % 50,
            vel_max=127,
            seed=seed,
            channel=1 + seed % 16,
        )


@pytest.mark.parametrize("p", list(_params_sweep()), ids=lambda p: f"seed{p.seed}")
@pytest.mark.parametrize(
    ("sr", "bpm"), [(48000, 133.0), (44100, 128.0), (96000, 1000.0)]
)
def test_matches_the_python_port_it_replaced(p, sr, bpm):
    # Existing projects (random rhythm, scale pitch) must play the same notes
    # at the same samples as before generation moved to C. 96 kHz at 1000 BPM
    # gives more events than one 256-event buffer holds.
    old = ref.SequencerParams(**{k: getattr(p, k) for k in vars(ref.SequencerParams())})
    ref.clamp_params(old)
    s1 = 10 * sr
    expected = ref.events(old, float(sr), bpm, 0, s1)
    assert expected
    assert _sequencer.events(p, float(sr), bpm, 0, s1) == expected
    # Block splits give the same events. Single-sample blocks cover 0.5 s.
    for block, end in ((1, sr // 2), (333, s1), (4096, s1)):
        got = []
        for s0 in range(0, end, block):
            got += [
                (s0 + at, st, d1, d2)
                for at, st, d1, d2 in _sequencer.events(
                    p, float(sr), bpm, s0, min(s0 + block, end)
                )
            ]
        assert got == [e for e in expected if e[0] < end]


def _maximally_even(on: list[int], n: int) -> bool:
    gaps = [(on[(k + 1) % len(on)] - on[k]) % n or n for k in range(len(on))]
    return max(gaps) - min(gaps) <= 1


@pytest.mark.parametrize("steps", [1, 5, 8, 12, 16, 13, 32])
def test_euclidean_spreads_hits_evenly(steps):
    for hits in range(steps + 1):
        on = _step_ons(SequencerParams(steps=steps, rhythm="euclidean", hits=hits))
        assert len(on) == hits
        if hits:
            assert _maximally_even(on, steps), (steps, hits, on)


def test_euclidean_three_over_eight_and_rotation():
    p = SequencerParams(steps=8, rhythm="euclidean", hits=3)
    assert _step_ons(p) == [0, 3, 6]  # x..x..x.
    p.rotate = 1
    assert _step_ons(p) == [2, 5, 7]  # the pattern shifted one step left
    p.rotate = -7  # taken modulo steps
    assert _step_ons(p) == [2, 5, 7]


def test_euclidean_ignores_density_and_mutate_keeps_the_rhythm():
    base = SequencerParams(steps=16, rhythm="euclidean", hits=5, seed=3)
    on = _step_ons(base, loops=4)
    for density, mutate in itertools.product((0.0, 1.0), (0.0, 1.0)):
        p = SequencerParams(**{**vars(base), "density": density, "mutate": mutate})
        assert _step_ons(p, loops=4) == on
    # mutate still varies pitch from loop to loop.
    p = SequencerParams(**{**vars(base), "mutate": 1.0})
    step = p.rate * 60.0 * SR / 120.0
    notes = [
        n for _, _, n, _ in _ons(_sequencer.events(p, SR, 120.0, 0, round(64 * step)))
    ]
    assert notes[:5] != notes[5:10]


def test_fixed_pitch_plays_one_note_with_random_velocity():
    p = SequencerParams(pitch="fixed", note=38, vel_min=20, vel_max=120, density=1.0)
    ons = _ons(_sequencer.events(p, SR, 120.0, 0, 4 * SR))
    assert {n for _, _, n, _ in ons} == {38}
    assert len({v for _, _, _, v in ons}) > 1
    assert all(20 <= v <= 120 for _, _, _, v in ons)


def test_out_of_range_fields_are_clamped():
    p = SequencerParams(steps=8, rhythm="euclidean", hits=99, note=500, pitch="fixed")
    ons = _ons(_sequencer.events(p, SR, 120.0, 0, SR))
    assert [n for _, _, n, _ in ons] == [127] * 8  # hits clamp to steps
    huge = SequencerParams(steps=2**80, rate=math.nan, rotate=-(2**70))
    assert _sequencer.events(huge, SR, 120.0, 0, SR)  # 64 steps of 1/16


def test_bad_tempo_or_range_gives_no_events():
    p = SequencerParams(density=1.0)
    for sr, bpm, s0, s1 in (
        (SR, 0.0, 0, SR),
        (SR, math.nan, 0, SR),
        (math.inf, 120.0, 0, SR),
        (SR, 120.0, SR, SR),
        (SR, 1e9, 0, SR),  # a step shorter than one sample
    ):
        assert _sequencer.events(p, sr, bpm, s0, s1) == []


def test_steps_rhythm_plays_the_cells_as_drawn():
    p = SequencerParams(
        steps=8,
        rhythm="steps",
        cells=0b10010001 | (1 << 9),  # steps 0, 4, 7; bit 9 is past `steps`
        pitch="fixed",
        note=40,
        cell_velocity=[127, 0, 0, 0, 33],
        mutate=1.0,  # varies generated velocity only, never the cells
    )
    assert _step_ons(p, loops=3) == [k + 8 * b for b in range(3) for k in (0, 4, 7)]
    ons = _ons(_sequencer.events(p, SR, 120.0, 0, SR))
    assert [v for _, _, _, v in ons][:2] == [127, 33]
    assert {n for _, _, n, _ in ons} == {40}


def test_steps_pitch_plays_each_cells_note():
    p = SequencerParams(
        steps=4, rhythm="steps", cells=0b1111, pitch="steps", cell_note=[36, 48, 43, 0]
    )
    ons = _ons(_sequencer.events(p, SR, 120.0, 0, SR // 2))
    assert [n for _, _, n, _ in ons] == [36, 48, 43, 0]


def test_lanes_merge_in_time_order_with_note_offs_first():
    # Polymeter: 16 sixteenths against 12 triplet eighths, full gates so
    # note-offs share samples with note-ons of the other lane.
    kick = SequencerParams(
        steps=16, rhythm="euclidean", hits=5, pitch="fixed", note=36, gate=1.0
    )
    tom = SequencerParams(
        steps=12,
        rate=1.0 / 3.0,
        rhythm="euclidean",
        hits=7,
        pitch="fixed",
        note=45,
        gate=1.0,
        channel=2,
    )
    s1 = 8 * SR
    merged = _sequencer.lanes_events([kick, tom], SR, 120.0, 0, s1)
    each = _sequencer.events(kick, SR, 120.0, 0, s1) + _sequencer.events(
        tom, SR, 120.0, 0, s1
    )
    # Same events; sorted by (sample, note-off first), each lane's order kept.
    assert sorted(merged) == sorted(each)
    assert merged == sorted(each, key=lambda e: (e[0], e[1] & 0xF0 == 0x90))
    for block in (1, 500):
        end = s1 if block > 1 else SR // 2
        got = []
        for s0 in range(0, end, block):
            got += [
                (s0 + at, *rest)
                for at, *rest in _sequencer.lanes_events(
                    [kick, tom], SR, 120.0, s0, min(s0 + block, end)
                )
            ]
        assert got == [e for e in merged if e[0] < end]


def test_every_note_lasts_at_least_one_sample():
    # A 30-sample step at gate 0.01 rounds the note-off onto the note-on.
    p = SequencerParams(rate=1.0 / 16.0, gate=0.01, density=1.0)
    ev = _sequencer.events(p, 8000.0, 999.0, 0, 8000)
    ons = [e[0] for e in ev if e[1] & 0xF0 == 0x90]
    offs = [e[0] for e in ev if e[1] & 0xF0 == 0x80]
    assert len(ons) > 100
    assert all(off - on >= 1 for on, off in zip(ons, offs))


def _lane_notes(lanes, seconds=2.0):
    ev = _sequencer.lanes_events(lanes, SR, 120.0, 0, round(seconds * SR))
    return sorted({d1 for _, st, d1, _ in _ons(ev)})


def _drum_lanes(**flags):
    # Three fixed-pitch lanes; flags maps a note to {"mute": .., "solo": ..}.
    return [
        SequencerParams(
            rhythm="euclidean", hits=4, pitch="fixed", note=n, **flags.get(str(n), {})
        )
        for n in (36, 38, 42)
    ]


def test_a_muted_lane_plays_nothing():
    assert _sequencer.events(SequencerParams(mute=True), SR, 120.0, 0, SR * 4) == []
    assert _lane_notes(_drum_lanes(**{"38": {"mute": True}})) == [36, 42]


def test_solo_plays_only_soloed_lanes_and_mute_wins():
    assert _lane_notes(_drum_lanes(**{"42": {"solo": True}})) == [42]
    both = {"36": {"solo": True}, "42": {"solo": True}}
    assert _lane_notes(_drum_lanes(**both)) == [36, 42]
    # A soloed lane that is also muted stays silent; the solo still
    # silences the others.
    clash = {"36": {"solo": True, "mute": True}, "42": {"solo": True}}
    assert _lane_notes(_drum_lanes(**clash)) == [42]
    # One lane alone: solo changes nothing.
    assert _sequencer.events(
        SequencerParams(solo=True), SR, 120.0, 0, SR
    ) == _sequencer.events(SequencerParams(), SR, 120.0, 0, SR)
