"""Live-only views and output protection in the desktop app.

Drives `minihost_desktop --live-selftest`, which runs the LiveEngine
callback with no audio device, and checks:

- `device_output.protect`: the device sum is clipped to +-1, and a chunk
  holding a NaN or infinity is muted (printed as `protect_mutes=<n>`);
- `scope`: min/max bins reach the queue the canvas drains
  (`<project>.scope.txt`);
- `midi_monitor`: events reach the queue the canvas drains
  (`<project>.monitor.txt`);
- the MIDI channel and CC maps, through a `midi_output` (`<project>.midi.txt`).

Also checks that the Python renderer loads these kinds. Design:
docs/dev/new_nodes.md.
"""

from __future__ import annotations

import json
import re
import subprocess

import numpy as np
import pytest

import minihost
from minihost import audio_io

from desktop_helpers import DESKTOP_BIN, skip_if_no_desktop

SR = 48000
FRAMES = 4800  # duration_seconds 0.1


def _write(tmp_path, nodes, edges, name="p"):
    proj = tmp_path / f"{name}.json"
    proj.write_text(
        json.dumps(
            {
                "minihost_project_version": 1,
                "sample_rate": SR,
                "block_size": 256,
                "duration_seconds": FRAMES / SR,
                "nodes": [
                    {
                        "id": "out",
                        "kind": "output",
                        "channels": 2,
                        "sink": str(tmp_path / "out.wav"),
                        "bit_depth": 32,
                    },
                    *nodes,
                ],
                "edges": edges,
            }
        )
    )
    return proj


def _selftest(proj) -> str:
    res = subprocess.run(
        [str(DESKTOP_BIN), f"--live-selftest={proj}"],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert res.returncode == 0, f"stdout:{res.stdout}\nstderr:{res.stderr}"
    return res.stdout


def _mutes(stdout: str) -> int:
    m = re.search(r"protect_mutes=(\d+)", stdout)
    assert m, stdout
    return int(m.group(1))


def _device(proj):
    dev, _ = audio_io.read_audio(str(proj.with_suffix(".device.wav")), as_=np.ndarray)
    return dev


def _loud_sine(gain, protect=None):
    spk = {"id": "spk", "kind": "device_output", "channels": 2}
    if protect is not None:
        spk["protect"] = protect
    nodes = [
        {
            "id": "sig",
            "kind": "test_signal",
            "channels": 2,
            "type": "sine",
            "freq": 1000.0,
            "level_db": 0.0,
        },
        {"id": "g", "kind": "gain", "channels": 2, "gain": gain},
        spk,
    ]
    edges = [
        {"src": "sig", "dst": "out"},
        {"src": "sig", "dst": "g"},
        {"src": "g", "dst": "spk"},
    ]
    return nodes, edges


@skip_if_no_desktop
def test_protect_clips_the_device_output(tmp_path):
    proj = _write(tmp_path, *_loud_sine(3.0))
    assert _mutes(_selftest(proj)) == 0
    dev = _device(proj)
    assert np.abs(dev).max() == 1.0
    assert np.count_nonzero(np.abs(dev) == 1.0) > 100


@skip_if_no_desktop
def test_protect_off_passes_the_full_level(tmp_path):
    proj = _write(tmp_path, *_loud_sine(3.0, protect=False))
    assert _mutes(_selftest(proj)) == 0
    assert np.abs(_device(proj)).max() > 2.9


@skip_if_no_desktop
def test_protect_mutes_non_finite_output(tmp_path):
    # A float gain of 1e39 is infinite; sin(0) * inf is NaN.
    proj = _write(tmp_path, *_loud_sine(1e39))
    assert _mutes(_selftest(proj)) > 0
    dev = _device(proj)
    assert np.isfinite(dev).all()
    assert not dev.any()


@skip_if_no_desktop
def test_protect_off_is_saved_and_on_is_omitted(tmp_path):
    nodes, edges = _loud_sine(1.0, protect=False)
    nodes.append({"id": "spk2", "kind": "device_output", "channels": 2})
    edges.append({"src": "g", "dst": "spk2"})
    proj = _write(tmp_path, nodes, edges)
    res = subprocess.run(
        [str(DESKTOP_BIN), f"--save-roundtrip={proj}"],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert res.returncode == 0, res.stderr
    saved = {
        n["id"]: n
        for n in json.loads((tmp_path / "p.resaved.json").read_text())["nodes"]
    }
    assert saved["spk"]["protect"] is False
    assert "protect" not in saved["spk2"]


@skip_if_no_desktop
def test_scope_queues_min_max_bins(tmp_path):
    nodes = [
        {
            "id": "sig",
            "kind": "test_signal",
            "channels": 2,
            "type": "sine",
            "freq": 440.0,
            "level_db": -6.0,
        },
        {"id": "sc", "kind": "scope", "channels": 2, "window_ms": 50.0},
    ]
    edges = [{"src": "sig", "dst": "out"}, {"src": "sig", "dst": "sc"}]
    proj = _write(tmp_path, nodes, edges)
    _selftest(proj)
    sid, bins, bin_frames, lo, hi = proj.with_suffix(".scope.txt").read_text().split()
    assert sid == "sc"
    assert int(bin_frames) == round(0.05 * SR / 128)
    # Two takes of FRAMES each, plus one stopped callback.
    assert int(bins) >= 2 * FRAMES // int(bin_frames)
    amp = 10 ** (-6 / 20)
    assert float(lo) == pytest.approx(-amp, abs=1e-3)
    assert float(hi) == pytest.approx(amp, abs=1e-3)


def _midi_source(tmp_path):
    mf = minihost.MidiFile()
    tpq = mf.ticks_per_quarter
    mf.add_tempo(0, 0, 120.0)
    # All within the 0.1 s render: a beat is 0.5 s at 120 BPM.
    mf.add_note_on(0, 0, 0, 60, 100)
    mf.add_control_change(0, tpq // 16, 0, 1, 127)
    mf.add_note_off(0, tpq // 8, 0, 60, 0)
    mf.add_note_on(0, tpq // 8, 2, 64, 90)
    mf.add_note_off(0, tpq * 3 // 16, 2, 64, 0)
    mid = tmp_path / "notes.mid"
    mf.save(str(mid))
    return mid


def _midi_doc_nodes(tmp_path):
    # file -> channel map (ch 1 -> 4, ch 3 dropped) -> CC map (1 -> 74,
    # inverted) -> midi_output and midi_monitor. A test signal supplies the
    # audio output Live needs.
    cmap = list(range(16))
    cmap[0] = 3
    cmap[2] = -1
    nodes = [
        {"id": "sig", "kind": "test_signal", "channels": 2, "level_db": -40.0},
        {"id": "mi", "kind": "midi_input", "source": str(_midi_source(tmp_path))},
        {"id": "chm", "kind": "midi_channel_map", "map": cmap},
        {
            "id": "ccm",
            "kind": "midi_cc_map",
            "src_cc": 1,
            "dst_cc": 74,
            "out_min": 127,
            "out_max": 0,
        },
        {"id": "mo", "kind": "midi_output"},
        {"id": "mon", "kind": "midi_monitor"},
    ]
    edges = [
        {"src": "sig", "dst": "out"},
        {"src": "mi", "dst": "chm", "kind": "midi"},
        {"src": "chm", "dst": "ccm", "kind": "midi"},
        {"src": "ccm", "dst": "mo", "kind": "midi"},
        {"src": "ccm", "dst": "mon", "kind": "midi"},
    ]
    return nodes, edges


EXPECTED = [(0x93, 60, 100), (0xB3, 74, 0), (0x83, 60, 0)]


@skip_if_no_desktop
def test_midi_maps_and_monitor_in_live(tmp_path):
    proj = _write(tmp_path, *_midi_doc_nodes(tmp_path))
    _selftest(proj)

    out = [
        tuple(int(x) for x in line.split()[1:])
        for line in proj.with_suffix(".midi.txt").read_text().splitlines()
    ]
    # Two takes; a note-off on Stop may follow each.
    assert out[:3] == EXPECTED

    lines = proj.with_suffix(".monitor.txt").read_text().splitlines()
    total = int(lines[-1].split()[-1])
    events = [tuple(int(x) for x in ln.split()[2:]) for ln in lines[:-1]]
    assert all(ln.startswith("mon ") for ln in lines)
    assert total == len(events)
    assert events == out
    # Frames are transport positions: the first take starts at 0.
    assert int(lines[0].split()[1]) == 0


def test_python_loads_live_only_kinds_and_maps(tmp_path):
    nodes, edges = _midi_doc_nodes(tmp_path)
    nodes[4]["sink"] = "out.mid"  # mo
    nodes += [
        {"id": "sc", "kind": "scope", "channels": 2, "window_ms": 20.0},
        {"id": "spk", "kind": "device_output", "channels": 2, "protect": False},
    ]
    edges += [{"src": "sig", "dst": "sc"}, {"src": "sig", "dst": "spk"}]
    proj = _write(tmp_path, nodes, edges)
    minihost.render_project(proj)
    from minihost.render import midi_file_to_events

    got = [e[1:] for e in midi_file_to_events(str(tmp_path / "out.mid"), float(SR))]
    assert got == EXPECTED


@pytest.mark.parametrize(
    "node, match",
    [
        ({"id": "spk", "kind": "device_output", "protect": 1}, "protect"),
        ({"id": "sc", "kind": "scope", "window_ms": 0}, "window_ms"),
        ({"id": "c", "kind": "midi_channel_map", "map": [0] * 15}, "map"),
        ({"id": "c", "kind": "midi_cc_map", "src_cc": 200}, "src_cc"),
    ],
)
def test_python_rejects_bad_fields(tmp_path, node, match):
    proj = _write(
        tmp_path,
        [{"id": "sig", "kind": "test_signal"}, node],
        [{"src": "sig", "dst": "out"}],
    )
    with pytest.raises(minihost.ProjectError, match=match):
        minihost.render_project(proj)
