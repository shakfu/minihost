"""Desktop live mode with file inputs and recorded file outputs.

Drives `minihost_desktop --live-selftest=<path>`, which runs the
LiveEngine callback without an audio device: two transport takes of the
project length with a Stop between them, or one looped take. Live mode
used to feed file inputs silence and never write file outputs.

Also covers `--render-tail`, which extends an offline render past the
input length.
"""

from __future__ import annotations

import json
import subprocess

import numpy as np

import minihost
from minihost import audio_io

from desktop_helpers import DESKTOP_BIN, skip_if_no_desktop

SR = 48000
FRAMES = 12000  # not a multiple of the 300-frame callback or 256 block


def _project(tmp_path, src):
    in_wav = tmp_path / "in.wav"
    audio_io.write_audio(str(in_wav), src, SR, bit_depth=32)
    out_wav = tmp_path / "out.wav"
    proj = tmp_path / "p.json"
    proj.write_text(
        json.dumps(
            {
                "minihost_project_version": 1,
                "sample_rate": SR,
                "block_size": 256,
                "nodes": [
                    {"id": "in", "kind": "input", "channels": 2, "source": str(in_wav)},
                    {
                        "id": "out",
                        "kind": "output",
                        "channels": 2,
                        "sink": str(out_wav),
                        "bit_depth": 32,
                    },
                    {"id": "spk", "kind": "device_output", "channels": 2},
                ],
                "edges": [{"src": "in", "dst": "out"}, {"src": "in", "dst": "spk"}],
            }
        )
    )
    return proj, out_wav


def _source():
    rng = np.random.default_rng(7)
    return (rng.standard_normal((2, FRAMES)) * 0.1).astype(np.float32)


def _run(*args):
    res = subprocess.run(
        [str(DESKTOP_BIN), *args], capture_output=True, text=True, timeout=60
    )
    assert res.returncode == 0, f"stdout:{res.stdout}\nstderr:{res.stderr}"


@skip_if_no_desktop
def test_live_plays_file_inputs_and_records_outputs(tmp_path):
    src = _source()
    proj, out_wav = _project(tmp_path, src)
    _run(f"--live-selftest={proj}")

    # Device output: the file, twice. The second take starts from 0
    # because Stop rewinds.
    device, _ = audio_io.read_audio(
        str(proj.with_suffix(".device.wav")), as_=np.ndarray
    )
    assert device.shape == (2, 2 * FRAMES)
    np.testing.assert_array_equal(device[:, :FRAMES], src)
    np.testing.assert_array_equal(device[:, FRAMES:], src)

    # Recording: Play overwrites the sink, so it holds the second take.
    rec, _ = audio_io.read_audio(str(out_wav), as_=np.ndarray)
    assert rec.shape == src.shape
    np.testing.assert_array_equal(rec, src)


@skip_if_no_desktop
def test_live_loop_repeats_file_inputs(tmp_path):
    src = _source()
    proj, out_wav = _project(tmp_path, src)
    _run(f"--live-selftest={proj}", "--live-loop")

    # One take of 2.5 file lengths: the file wraps twice, and the
    # recording grows with it.
    want = np.tile(src, 3)[:, : FRAMES * 5 // 2]
    device, _ = audio_io.read_audio(
        str(proj.with_suffix(".device.wav")), as_=np.ndarray
    )
    np.testing.assert_array_equal(device, want)
    rec, _ = audio_io.read_audio(str(out_wav), as_=np.ndarray)
    np.testing.assert_array_equal(rec, want)


@skip_if_no_desktop
def test_live_small_callbacks_chunk_file_inputs(tmp_path):
    # A device callback shorter than the project block is the usual case.
    # The planar input buffers are cleared per channel; a single memset
    # left channel 1 holding the previous callback's tail.
    src = _source()
    proj, out_wav = _project(tmp_path, src)
    _run(f"--live-selftest={proj}", "--live-callback=100")

    device, _ = audio_io.read_audio(
        str(proj.with_suffix(".device.wav")), as_=np.ndarray
    )
    np.testing.assert_array_equal(device, np.tile(src, 2))
    rec, _ = audio_io.read_audio(str(out_wav), as_=np.ndarray)
    np.testing.assert_array_equal(rec, src)


@skip_if_no_desktop
def test_live_device_input_reaches_outputs_with_small_callbacks(tmp_path):
    src = _source()
    in_wav = tmp_path / "mic.wav"
    audio_io.write_audio(str(in_wav), src, SR, bit_depth=32)
    out_wav = tmp_path / "out.wav"
    proj = tmp_path / "p.json"
    proj.write_text(
        json.dumps(
            {
                "minihost_project_version": 1,
                "sample_rate": SR,
                "block_size": 256,
                "nodes": [
                    {"id": "mic", "kind": "device_input", "channels": 2},
                    {
                        "id": "out",
                        "kind": "output",
                        "channels": 2,
                        "sink": str(out_wav),
                        "bit_depth": 32,
                    },
                    {"id": "spk", "kind": "device_output", "channels": 2},
                ],
                "edges": [{"src": "mic", "dst": "out"}, {"src": "mic", "dst": "spk"}],
            }
        )
    )
    # 70 does not divide FRAMES, so the last callback is a partial one.
    _run(
        f"--live-selftest={proj}",
        "--live-callback=70",
        f"--live-device-input={in_wav}",
    )

    device, _ = audio_io.read_audio(
        str(proj.with_suffix(".device.wav")), as_=np.ndarray
    )
    np.testing.assert_array_equal(device, np.tile(src, 2))
    rec, _ = audio_io.read_audio(str(out_wav), as_=np.ndarray)
    np.testing.assert_array_equal(rec, src)


@skip_if_no_desktop
def test_render_tail_extends_the_render(tmp_path):
    src = _source()
    proj, out_wav = _project(tmp_path, src)
    _run(f"--render-project={proj}", "--render-tail=0.5")

    out, _ = audio_io.read_audio(str(out_wav), as_=np.ndarray)
    assert out.shape == (2, FRAMES + SR // 2)
    np.testing.assert_array_equal(out[:, :FRAMES], src)
    assert not out[:, FRAMES:].any()


# ------------------------------------------------------------- MIDI file --
#
# midi_input -> midi_output, read back from <project>.midi.txt. The
# self-test renders in 300-frame callbacks, plus one stopped callback
# after each take, which carries the Stop note-offs.

BEAT = SR // 2  # 120 BPM
CALLBACK = 300
# (beat, on/off, note). Note 67 is held from beat 1.75 to beat 3.
NOTES = [
    (0, "on", 60),
    (0.5, "off", 60),
    (1, "on", 64),
    (1.5, "off", 64),
    (1.75, "on", 67),
    (3, "off", 67),
]


def _midi_project(tmp_path, duration, notes=NOTES):
    mf = minihost.MidiFile()
    tpq = mf.ticks_per_quarter
    mf.add_tempo(0, 0, 120.0)
    for beat, kind, note in notes:
        tick = int(beat * tpq)
        if kind == "on":
            mf.add_note_on(0, tick, 0, note, 100)
        else:
            mf.add_note_off(0, tick, 0, note, 0)
    mid = tmp_path / "notes.mid"
    mf.save(str(mid))
    # LiveEngine needs an audio output; a silent passthrough supplies one.
    silent = tmp_path / "silent.wav"
    audio_io.write_audio(str(silent), np.zeros((2, 4800), np.float32), SR, bit_depth=24)
    proj = tmp_path / "m.json"
    proj.write_text(
        json.dumps(
            {
                "minihost_project_version": 1,
                "sample_rate": SR,
                "block_size": 512,
                "duration_seconds": duration,
                "nodes": [
                    {"id": "in", "kind": "input", "channels": 2, "source": str(silent)},
                    {
                        "id": "out",
                        "kind": "output",
                        "channels": 2,
                        "sink": str(tmp_path / "out.wav"),
                        "bit_depth": 24,
                    },
                    {"id": "mi", "kind": "midi_input", "source": str(mid)},
                    {"id": "mo", "kind": "midi_output"},
                ],
                "edges": [
                    {"src": "in", "dst": "out"},
                    {"src": "mi", "dst": "mo", "kind": "midi"},
                ],
            }
        )
    )
    return proj


def _midi_log(proj):
    events = []
    for line in proj.with_suffix(".midi.txt").read_text().splitlines():
        frame, status, d1, d2 = (int(x) for x in line.split())
        on = status & 0xF0 == 0x90 and d2 > 0
        events.append((frame, "on" if on else "off", d1))
    return events


def _file_events(base, start, end):
    """File events with frames in [start, end), shifted to base."""
    out = []
    for beat, kind, note in NOTES:
        f = int(beat * BEAT)
        if start <= f < end:
            out.append((base + f - start, kind, note))
    return out


@skip_if_no_desktop
def test_live_plays_midi_file_and_releases_held_notes_on_stop(tmp_path):
    proj = _midi_project(tmp_path, 1.25)
    take = int(1.25 * SR)  # ends while note 67 is held
    _run(f"--live-selftest={proj}")

    want = []
    for base in (0, take + CALLBACK):
        want += _file_events(base, 0, take)
        want.append((base + take, "off", 67))  # Stop releases it
    assert _midi_log(proj) == want


@skip_if_no_desktop
def test_live_stop_and_play_in_one_callback_rewinds_and_releases(tmp_path):
    # Stop and Play before the next callback: the engine saw the transport
    # still playing, so it neither rewound in time nor released note 67.
    proj = _midi_project(tmp_path, 1.25)
    take = int(1.25 * SR)
    _run(f"--live-selftest={proj}", "--live-restart")

    want = _file_events(0, 0, take)
    want.append((take, "off", 67))  # released as the second take starts
    want += _file_events(take, 0, take)
    want.append((2 * take, "off", 67))
    assert _midi_log(proj) == want


@skip_if_no_desktop
def test_live_loops_midi_file_and_releases_held_notes_at_the_wrap(tmp_path):
    loop = int(1.01 * SR)  # wraps mid-callback; note 67 held at the end
    proj = _midi_project(tmp_path, 1.01)
    _run(f"--live-selftest={proj}", "--live-loop")

    total = loop * 5 // 2
    want = []
    for k in range(3):
        want += _file_events(k * loop, 0, min(loop, total - k * loop))
        if k < 2:
            want.append(((k + 1) * loop, "off", 67))
    want.append((total, "off", 64))  # held at Stop
    assert _midi_log(proj) == want


@skip_if_no_desktop
def test_live_releases_every_voice_of_an_overlapping_note_on_stop(tmp_path):
    # Two note-ons for note 60 and one note-off: the second voice still
    # sounds at Stop. The engine tracked a note as on/off, so the first
    # note-off cleared it and Stop released nothing.
    notes = [(0, "on", 60), (0.25, "on", 60), (0.5, "off", 60)]
    proj = _midi_project(tmp_path, 0.75, notes)
    take = int(0.75 * SR)
    _run(f"--live-selftest={proj}")

    want = []
    for base in (0, take + CALLBACK):
        want += [(base + int(b * BEAT), k, n) for b, k, n in notes]
        want.append((base + take, "off", 60))  # Stop releases the second
    assert _midi_log(proj) == want


@skip_if_no_desktop
def test_live_midi_loop_wrap_on_a_callback_boundary(tmp_path):
    # 48000 frames is a whole number of 300-frame callbacks, so the wrap
    # falls between chunks. The release lands on the last sample before it.
    proj = _midi_project(tmp_path, 1.0)
    loop = SR
    _run(f"--live-selftest={proj}", "--live-loop")

    total = loop * 5 // 2
    want = []
    for k in range(3):
        want += _file_events(k * loop, 0, min(loop, total - k * loop))
        if k < 2:
            want.append(((k + 1) * loop - 1, "off", 67))
    assert _midi_log(proj) == want


@skip_if_no_desktop
def test_live_recording_longer_than_the_fifo_is_complete(tmp_path):
    # The recorder buffers 2 s. The self-test runs faster than real time,
    # so a 4 s take used to overflow it and lose most of the recording.
    src = (np.random.default_rng(9).standard_normal((2, 4 * SR)) * 0.1).astype(
        np.float32
    )
    proj, out_wav = _project(tmp_path, src)
    _run(f"--live-selftest={proj}")
    rec, _ = audio_io.read_audio(str(out_wav), as_=np.ndarray)
    assert rec.shape == src.shape
    np.testing.assert_array_equal(rec, src)


@skip_if_no_desktop
def test_live_metronome_clicks_on_the_beat(tmp_path):
    # The metronome read the transport after it had advanced past the
    # chunk, so every click came one chunk early and beat 0 never sounded.
    in_wav = tmp_path / "in.wav"
    audio_io.write_audio(str(in_wav), np.zeros((2, SR), np.float32), SR, bit_depth=32)
    out_wav = tmp_path / "out.wav"
    proj = tmp_path / "p.json"
    proj.write_text(
        json.dumps(
            {
                "minihost_project_version": 1,
                "sample_rate": SR,
                "block_size": 256,
                "bpm": 120,
                "nodes": [
                    {"id": "in", "kind": "input", "channels": 2, "source": str(in_wav)},
                    {"id": "click", "kind": "metronome", "channels": 2},
                    {
                        "id": "out",
                        "kind": "output",
                        "channels": 2,
                        "sink": str(out_wav),
                        "bit_depth": 32,
                    },
                    {"id": "spk", "kind": "device_output", "channels": 2},
                ],
                "edges": [
                    {"src": "click", "dst": "out"},
                    {"src": "in", "dst": "spk"},
                ],
            }
        )
    )
    _run(f"--live-selftest={proj}")
    rec, _ = audio_io.read_audio(str(out_wav), as_=np.ndarray)

    # A click is sin(2 pi f k / sr) under a decay, so its first nonzero
    # sample is one after the beat. At 120 bpm a beat is SR / 2 samples.
    sounding = np.flatnonzero(np.abs(rec[0]) > 0)
    starts = sounding[np.insert(np.diff(sounding) > 1000, 0, True)]
    np.testing.assert_array_equal(starts, [1, SR // 2 + 1])


@skip_if_no_desktop
def test_failed_play_keeps_earlier_takes(tmp_path):
    # Play deleted each sink before opening the next, so a sink that could
    # not be opened lost the previous take of every sink before it.
    src = _source()
    proj, out_wav = _project(tmp_path, src)
    doc = json.loads(proj.read_text())
    locked = tmp_path / "locked"
    locked.mkdir()
    doc["nodes"].append(
        {
            "id": "out2",
            "kind": "output",
            "channels": 2,
            "sink": str(locked / "out2.wav"),
            "bit_depth": 32,
        }
    )
    doc["edges"].append({"src": "in", "dst": "out2"})
    proj.write_text(json.dumps(doc))
    _run(f"--live-selftest={proj}")
    take = out_wav.read_bytes()

    locked.chmod(0o500)  # out2.wav can no longer be created
    try:
        res = subprocess.run(
            [str(DESKTOP_BIN), f"--live-selftest={proj}"],
            capture_output=True,
            text=True,
            timeout=60,
        )
    finally:
        locked.chmod(0o700)
    assert res.returncode == 1
    assert "cannot open" in res.stderr
    assert out_wav.read_bytes() == take
    assert not out_wav.with_name("out.wav.part").exists()


@skip_if_no_desktop
def test_live_beats_follow_the_sample_position_after_a_tempo_change(tmp_path):
    # Plugins summed beats per block, so after a BPM change their playhead
    # disagreed with the sequencer and metronome, which use
    # position_samples * bpm.
    # The selftest also restarts the engine as a graph edit does: that
    # reset the loop region to the whole project and rewound to 0.
    proj, _ = _project(tmp_path, _source())
    res = subprocess.run(
        [str(DESKTOP_BIN), f"--live-transport-selftest={proj}"],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert res.returncode == 0, f"stdout:{res.stdout}\nstderr:{res.stderr}"
    assert "live-transport-selftest OK" in res.stderr


# 0.66 s: the wrap falls inside a 256-frame block, and 1920 samples after
# the beat-1 click has decayed, so clicks stay separate.
LOOP = 31680


def _loop_project(tmp_path, nodes, edges):
    in_wav = tmp_path / "in.wav"
    audio_io.write_audio(str(in_wav), np.zeros((2, LOOP), np.float32), SR, bit_depth=32)
    proj = tmp_path / "p.json"
    proj.write_text(
        json.dumps(
            {
                "minihost_project_version": 1,
                "sample_rate": SR,
                "block_size": 256,
                "bpm": 120,
                "nodes": [
                    {"id": "in", "kind": "input", "channels": 2, "source": str(in_wav)},
                    {"id": "spk", "kind": "device_output", "channels": 2},
                    *nodes,
                ],
                "edges": [{"src": "in", "dst": "spk"}, *edges],
            }
        )
    )
    return proj


@skip_if_no_desktop
def test_live_metronome_clicks_on_the_loop_start_after_a_wrap(tmp_path):
    # The metronome placed clicks by the block's start only, so after a
    # wrap inside a block it stayed on the pre-wrap grid and missed the
    # beat at the loop start.
    out_wav = tmp_path / "out.wav"
    proj = _loop_project(
        tmp_path,
        [
            {"id": "click", "kind": "metronome", "channels": 2},
            {
                "id": "out",
                "kind": "output",
                "channels": 2,
                "sink": str(out_wav),
                "bit_depth": 32,
            },
        ],
        [{"src": "click", "dst": "out"}],
    )
    _run(f"--live-selftest={proj}", "--live-loop")
    rec, _ = audio_io.read_audio(str(out_wav), as_=np.ndarray)
    assert rec.shape[1] == LOOP * 5 // 2

    sounding = np.flatnonzero(np.abs(rec[0]) > 0)
    starts = sounding[np.insert(np.diff(sounding) > 1000, 0, True)]
    beat = SR // 2
    want = [
        p * LOOP + b + 1
        for p in range(3)
        for b in (0, beat)
        if p * LOOP + b < len(rec[0])
    ]
    np.testing.assert_array_equal(starts, want)


@skip_if_no_desktop
def test_live_midi_clock_follows_a_loop_wrap(tmp_path):
    # Clock ticks after a wrap inside a block used the pre-wrap grid, and
    # nothing told the receiver the position had jumped.
    proj = _loop_project(
        tmp_path,
        [
            {"id": "clock", "kind": "midi_clock"},
            {"id": "mo", "kind": "midi_output"},
            {
                "id": "out",
                "kind": "output",
                "channels": 2,
                "sink": str(tmp_path / "out.wav"),
                "bit_depth": 24,
            },
        ],
        [
            {"src": "clock", "dst": "mo", "kind": "midi"},
            {"src": "in", "dst": "out"},
        ],
    )
    _run(f"--live-selftest={proj}", "--live-loop")
    events = [
        tuple(int(x) for x in line.split())
        for line in proj.with_suffix(".midi.txt").read_text().splitlines()
    ]
    tick = SR * 60 // (120 * 24)  # 1000 samples
    take = LOOP * 5 // 2
    want = [(0, 0xFA, 0, 0)]
    for p in range(3):
        if p:
            want.append((p * LOOP, 0xF2, 0, 0))  # back to position 0
        for t in range(0, LOOP, tick):
            if p * LOOP + t < take:
                want.append((p * LOOP + t, 0xF8, 0, 0))
    want.append((take, 0xFC, 0, 0))  # Stop
    assert events == want


# ----------------------------------------------------------------- SysEx --
#
# Device SysEx reaches a midi_output in place among short messages, alone
# and merged with a file's events, which carry SysEx of their own.

FILE_SYSEX = b"\xf0\x7d" + bytes(i & 0x7F for i in range(300)) + b"\xf7"
DEVICE_MIDI = [
    bytes([0x91, 70, 100]),
    b"\xf0\x43\x00\x00\x01\x1b" + bytes(i & 0x7F for i in range(156)) + b"\xf7",
    bytes([0x81, 70, 0]),
    b"\xf0\x43\x00\x09\x20\x00" + bytes((i * 7) & 0x7F for i in range(4096)) + b"\xf7",
    bytes([0x91, 72, 1]),
]


def _sysex_log(proj):
    events = []
    for line in proj.with_suffix(".midi.txt").read_text().splitlines():
        parts = line.split()
        if parts[1] == "sysex":
            events.append((int(parts[0]), bytes.fromhex(parts[2])))
        else:
            events.append((int(parts[0]), bytes(int(x) for x in parts[1:])))
    return events


def _sysex_project(tmp_path, with_file):
    proj = _midi_project(tmp_path, 1.0, notes=[(0, "on", 60), (1, "off", 60)])
    doc = json.loads(proj.read_text())
    mi = next(n for n in doc["nodes"] if n["id"] == "mi")
    if with_file:
        mf = minihost.MidiFile()
        tpq = mf.ticks_per_quarter
        mf.add_tempo(0, 0, 120.0)
        mf.add_note_on(0, 0, 0, 60, 100)
        mf.add_sysex(0, tpq // 2, FILE_SYSEX)
        mf.add_note_off(0, tpq, 0, 60, 0)
        assert mf.save(mi["source"])
    else:
        del mi["source"]
    proj.write_text(json.dumps(doc))
    midi_in = tmp_path / "midi_in.txt"
    midi_in.write_text("\n".join(m.hex() for m in DEVICE_MIDI))
    _run(f"--live-selftest={proj}", f"--live-midi-in={midi_in}")
    return _sysex_log(proj)


@skip_if_no_desktop
def test_live_device_sysex_reaches_the_graph_in_order(tmp_path):
    log = _sysex_project(tmp_path, with_file=False)
    assert [m for _, m in log] == DEVICE_MIDI
    assert all(0 <= f < CALLBACK for f, _ in log)


@skip_if_no_desktop
def test_live_device_sysex_merges_with_file_sysex(tmp_path):
    log = _sysex_project(tmp_path, with_file=True)
    assert [m for _, m in log if m in DEVICE_MIDI] == DEVICE_MIDI
    take = SR
    want = []
    for base in (0, take + CALLBACK):
        want += [
            (base, bytes([0x90, 60, 100])),
            (base + BEAT // 2, FILE_SYSEX),
            (base + BEAT, bytes([0x80, 60, 0])),
        ]
    assert [e for e in log if e[1] not in DEVICE_MIDI] == want
