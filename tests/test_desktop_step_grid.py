"""Editing a step_sequencer in its node body, through `--canvas-script`.

Cell positions come from the `grid` op, so the tests click where the
canvas draws. See docs/dev/note_patterns.md (Editing in the node body).
"""

from __future__ import annotations

import json
import subprocess

import pytest
from desktop_helpers import DESKTOP_BIN, skip_if_no_desktop
from test_desktop_canvas import _project, _script

pytestmark = skip_if_no_desktop

KICK = {
    "name": "kick",
    "steps": 16,
    "rhythm": "euclidean",
    "hits": 4,
    "pitch": "fixed",
    "note": 36,
}
HAT = {
    "name": "hat",
    "steps": 16,
    "rhythm": "steps",
    "cells": "..x...x...x...x.",
    "pitch": "fixed",
    "note": 42,
}


def _proj(tmp_path, *lanes):
    return _project(
        tmp_path,
        [
            {
                "id": "seq",
                "kind": "step_sequencer",
                "channel": 10,
                "lanes": list(lanes or (KICK, HAT)),
            }
        ],
    )


def _centre(r):
    x, y, w, h = r
    return [x + w / 2, y + h / 2]


def _grid(tmp_path, proj, ops=()):
    results, saved = _script(tmp_path, proj, [*ops, {"op": "grid", "id": "seq"}])
    return results[-1], saved


def _lanes(saved):
    return next(n for n in saved["nodes"] if n["id"] == "seq")["lanes"]


def _cells(on_row):
    return "".join("x" if c else "." for c in on_row)


def test_clicks_toggle_cells_and_a_generated_lane_becomes_drawn(tmp_path):
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    assert _cells(g["on"][0]) == "x...x...x...x..."  # euclidean 4/16
    ops = [
        {
            "op": "click",
            "x": _centre(g["cells"][0][2])[0],
            "y": _centre(g["cells"][0][2])[1],
        },
        {
            "op": "click",
            "x": _centre(g["cells"][0][4])[0],
            "y": _centre(g["cells"][0][4])[1],
        },
    ]
    g2, saved = _grid(tmp_path, proj, ops)
    assert _cells(g2["on"][0]) == "x.x.....x...x..."
    assert g2["velocity"][0][2] == 100  # a step turned on by hand
    kick = _lanes(saved)[0]
    assert kick["rhythm"] == "steps" and kick["cells"] == "x.x.....x...x..."
    assert kick["note"] == 36 and kick["pitch"] == "fixed"
    # Each click is one undo step; two undos restore the euclidean lane.
    _, saved = _script(tmp_path, proj, [*ops, {"op": "undo"}, {"op": "undo"}])
    assert _lanes(saved)[0]["rhythm"] == "euclidean"


def test_drags_paint_and_erase_along_a_lane_as_one_undo_step(tmp_path):
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    cells = g["cells"][1]
    paint = {"op": "drag", "from": _centre(cells[0]), "to": _centre(cells[5])}
    g2, _ = _grid(tmp_path, proj, [paint])
    assert _cells(g2["on"][1]) == "xxxxxxx...x...x."
    # From an on cell, a horizontal drag erases.
    erase = {"op": "drag", "from": _centre(cells[2]), "to": _centre(cells[11])}
    g3, _ = _grid(tmp_path, proj, [erase])
    assert _cells(g3["on"][1]) == "..............x."
    _, saved = _script(tmp_path, proj, [paint, {"op": "undo"}])
    assert _lanes(saved)[1]["cells"] == HAT["cells"]


BASS = {
    "name": "bass",
    "steps": 8,
    "rhythm": "steps",
    "cells": "x...x.x.",
    "pitch": "scale",
    "root": 36,
    "scale": "minor",
    "seed": 7,
}


def _shift_drag(cell, dx, dy):
    x, y = _centre(cell)
    return {"op": "drag", "from": [x, y], "to": [x + dx, y + dy], "shift": True}


def test_shift_drag_up_down_sets_the_note_only(tmp_path):
    proj = _proj(tmp_path, BASS)
    g, _ = _grid(tmp_path, proj)
    up = _shift_drag(g["cells"][0][0], 1, -12)
    g2, saved = _grid(tmp_path, proj, [up])
    assert g2["notes"][0][0] == g["notes"][0][0] + 3  # a semitone per 4 pixels
    assert g2["notes"][0][1:] == g["notes"][0][1:]  # the lane keeps its other notes
    assert g2["velocity"][0] == g["velocity"][0]
    lane = _lanes(saved)[0]
    assert lane["pitch"] == "steps" and lane["cell_note"][0] == g2["notes"][0][0]
    g3, _ = _grid(tmp_path, proj, [_shift_drag(g["cells"][0][0], 0, 8)])
    assert g3["notes"][0][0] == g["notes"][0][0] - 2
    _, saved = _script(tmp_path, proj, [up, {"op": "undo"}])
    assert _lanes(saved)[0]["pitch"] == "scale"


def test_shift_drag_left_right_sets_that_hits_velocity_only(tmp_path):
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    v0 = g["velocity"][1][2]
    g2, saved = _grid(tmp_path, proj, [_shift_drag(g["cells"][1][2], -30, 1)])
    assert g2["velocity"][1][2] == v0 - 30  # one per pixel
    # Not the other hits of the lane, nor the other lanes in the column.
    assert g2["velocity"][0] == g["velocity"][0]
    assert [v for j, v in enumerate(g2["velocity"][1]) if j != 2] == [
        v for j, v in enumerate(g["velocity"][1]) if j != 2
    ]
    hat = _lanes(saved)[1]
    assert hat["pitch"] == "fixed" and hat["cells"] == HAT["cells"]
    assert g2["notes"][1] == g["notes"][1]


def test_typing_a_note_into_a_clicked_cell(tmp_path):
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    off = g["cells"][1][0]  # hat step 1: off, F#2
    ops = [
        {"op": "click", "x": _centre(off)[0], "y": _centre(off)[1]},  # turns it on
        {"op": "key", "key": "spacebar"},  # and off again
        {"op": "key", "key": "e"},  # E in its octave; turns it on
        {"op": "key", "key": "3"},  # octave 3
        {"op": "grid", "id": "seq"},
    ]
    results, saved = _script(tmp_path, proj, ops)
    r = results[-1]
    assert r["on"][1][0] and r["notes"][1][0] == 52  # E3 (C2 = 36)
    assert r["velocity"][1][0] == 100
    assert r["notes"][1][2] == 42  # the others keep F#2
    assert r["cursor"] == "hat, step 1, on, velocity 100, note E3"
    # Each key is one undo step.
    _, saved = _script(tmp_path, proj, [*ops[:4], {"op": "undo"}])
    hat = _lanes(saved)[1]
    assert hat["cells"][0] == "x" and hat["cell_note"][0] == 40  # E2


def test_dragging_the_label_moves_the_node_without_editing(tmp_path):
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    x, y = _centre(g["labels"][0])
    results, saved = _script(
        tmp_path,
        proj,
        [
            {"op": "bounds"},
            {"op": "drag", "from": [x, y], "to": [x + 60, y + 20]},
            {"op": "bounds"},
        ],
    )
    before, after = results[0]["bounds"]["seq"], results[2]["bounds"]["seq"]
    assert after[0] - before[0] == 60 and after[1] - before[1] == 20
    assert _lanes(saved)[0]["rhythm"] == "euclidean"


def test_lane_menu_and_add_row(tmp_path):
    proj = _proj(tmp_path, KICK)
    g, _ = _grid(tmp_path, proj)
    results, saved = _script(
        tmp_path,
        proj,
        [
            {"op": "lane_menu", "id": "seq", "lane": 0},
            {"op": "click", "x": _centre(g["add"])[0], "y": _centre(g["add"])[1]},
            {
                "op": "lane_menu",
                "id": "seq",
                "lane": 1,
                "choose": "Euclidean",
                "fields": {"hits": 3, "rotate": 2},
            },
            {
                "op": "lane_menu",
                "id": "seq",
                "lane": 1,
                "choose": "Steps and Rate",
                "fields": {"steps": 8, "rate": 0.5},
            },
            {
                "op": "lane_menu",
                "id": "seq",
                "lane": 1,
                "choose": "Rename",
                "fields": {"name": "snare"},
            },
            {
                "op": "lane_menu",
                "id": "seq",
                "lane": 1,
                "choose": "Fixed Note",
                "fields": {"note": 38},
            },
            {"op": "grid", "id": "seq"},
        ],
    )
    enabled = {i["text"]: i["enabled"] for i in results[0]["items"]}
    assert enabled["Delete Lane"] is False and enabled["Add Lane"] is True
    rotated = "".join("x" if (i + 2) * 3 % 8 < 3 else "." for i in range(8))
    assert _cells(results[-1]["on"][1]) == rotated
    snare = _lanes(saved)[1]
    assert snare["name"] == "snare" and snare["steps"] == 8 and snare["rate"] == 0.5
    assert (
        snare["rhythm"] == "euclidean" and snare["hits"] == 3 and snare["rotate"] == 2
    )
    assert snare["note"] == 38
    _, saved = _script(
        tmp_path,
        proj,
        [
            {"op": "click", "x": _centre(g["add"])[0], "y": _centre(g["add"])[1]},
            {"op": "lane_menu", "id": "seq", "lane": 0, "choose": "Delete Lane"},
        ],
    )
    assert [lane.get("name") for lane in _lanes(saved)] == ["lane 2"]
    assert _lanes(saved)[0]["note"] == 48  # a new lane starts at C3


def test_keyboard_edits_cells_without_moving_the_node(tmp_path):
    proj = _proj(tmp_path)
    results, saved = _script(
        tmp_path,
        proj,
        [
            {"op": "select", "ids": ["seq"]},
            {"op": "bounds"},
            {"op": "key", "key": "return"},
            {"op": "key", "key": "cursor down"},
            {"op": "key", "key": "cursor right"},
            {"op": "key", "key": "spacebar"},
            {"op": "grid", "id": "seq"},
            {"op": "key", "key": "cursor right"},
            {"op": "key", "key": "alt + cursor right"},
            {"op": "grid", "id": "seq"},
            {"op": "key", "key": "escape"},
            {"op": "bounds"},
        ],
    )
    assert all(r.get("handled", True) for r in results if "handled" in r)
    assert results[6]["cursor"].startswith("hat, step 2, on")
    assert _cells(results[6]["on"][1]) == ".xx...x...x...x."
    v = results[9]["velocity"][1][2]
    assert v == results[6]["velocity"][1][2] + 8
    assert results[9]["cursor"] == f"hat, step 3, on, velocity {v}, note F#2"
    assert results[1]["bounds"]["seq"] == results[-1]["bounds"]["seq"]
    assert _lanes(saved)[1]["cell_velocity"][2] == v


def test_shift_drag_on_an_off_cell_does_not_edit(tmp_path):
    # Shift keeps its canvas meaning there: extend the selection.
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    x, y = _centre(g["cells"][1][0])
    _, saved = _script(
        tmp_path,
        proj,
        [{"op": "drag", "from": [x, y], "to": [x, y - 20], "shift": True}],
    )
    hat = _lanes(saved)[1]
    assert hat["cells"] == HAT["cells"] and hat["pitch"] == "fixed"


def test_alt_arrows_set_the_note_of_a_scale_lane(tmp_path):
    bass = {
        "name": "bass",
        "steps": 8,
        "rhythm": "steps",
        "cells": "x...x...",
        "pitch": "scale",
        "root": 36,
        "seed": 7,
    }
    proj = _proj(tmp_path, bass)
    g, _ = _grid(tmp_path, proj)
    before = g["notes"][0]
    results, saved = _script(
        tmp_path,
        proj,
        [
            {"op": "select", "ids": ["seq"]},
            {"op": "key", "key": "return"},
            {"op": "key", "key": "alt + cursor up"},
            {"op": "key", "key": "alt + cursor up"},
            {"op": "grid", "id": "seq"},
        ],
    )
    after = results[-1]["notes"][0]
    assert after[0] == before[0] + 2 and after[1:] == before[1:]
    names = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]
    name = f"{names[after[0] % 12]}{after[0] // 12 - 1}"
    assert results[-1]["cursor"].endswith(f"note {name}")
    lane = _lanes(saved)[0]
    assert lane["pitch"] == "steps" and lane["cell_note"][:5] == after[:5]


def _click(r):
    x, y = _centre(r)
    return {"op": "click", "x": x, "y": y}


def test_mute_and_solo_toggles_keep_the_cells(tmp_path):
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    ops = [_click(g["mute"][0]), _click(g["solo"][1])]
    g2, saved = _grid(tmp_path, proj, ops)
    kick, hat = _lanes(saved)
    assert kick["mute"] is True and "solo" not in kick
    assert hat["solo"] is True and "mute" not in hat
    # The grid still shows what each lane would play.
    assert g2["on"] == g["on"]
    # One undo step per toggle; a second click turns it off.
    _, saved = _script(tmp_path, proj, [*ops, {"op": "undo"}])
    assert "solo" not in _lanes(saved)[1] and _lanes(saved)[0]["mute"] is True
    _, saved = _script(tmp_path, proj, [*ops, _click(g["mute"][0])])
    assert "mute" not in _lanes(saved)[0]


def test_mute_and_solo_keys_and_spoken_state(tmp_path):
    proj = _proj(tmp_path)
    results, saved = _script(
        tmp_path,
        proj,
        [
            {"op": "select", "ids": ["seq"]},
            {"op": "key", "key": "return"},
            {"op": "key", "key": "M"},
            {"op": "grid", "id": "seq"},
            {"op": "key", "key": "cursor down"},
            {"op": "key", "key": "S"},
            {"op": "key", "key": "cursor up"},
            {"op": "key", "key": "M"},
            {"op": "grid", "id": "seq"},
        ],
    )
    assert results[3]["cursor"].endswith("lane muted")
    assert results[-1]["cursor"].endswith("lane silenced by solo")
    kick, hat = _lanes(saved)
    assert "mute" not in kick and hat["solo"] is True


def _set_note(step, note, lane=1, **more):
    return {
        "op": "lane_menu",
        "id": "seq",
        "lane": lane,
        "step": step,
        "choose": "Edit Step",
        "fields": {"note": note, **more},
    }


@pytest.mark.parametrize(
    ("text", "note"),
    [
        ("39", 39),
        ("Eb2", 39),
        ("d#2", 39),
        (" C4 ", 60),
        ("C-1", 0),
        ("G9", 127),
        ("B#3", 60),
        ("Cb4", 59),
        ("0", 0),
        ("127", 127),
    ],
)
def test_set_note_takes_a_name_or_number(tmp_path, text, note):
    proj = _proj(tmp_path)
    g, saved = _grid(tmp_path, proj, [_set_note(2, text)])
    assert g["notes"][1][2] == note
    hat = _lanes(saved)[1]
    assert hat["pitch"] == "steps" and hat["cell_note"][2] == note
    # The other steps keep the lane's fixed note.
    assert g["notes"][1][6] == 42


@pytest.mark.parametrize(
    "text", ["128", "-1", "H2", "C", "Eb", "C#x", "", "1e2", "G#9"]
)
def test_set_note_rejects_what_is_not_a_note(tmp_path, text):
    proj = _proj(tmp_path)
    results, saved = _script(tmp_path, proj, [_set_note(2, text)], ok=False)
    assert results[0]["error"] == "invalid fields for Edit Step"
    hat = _lanes(saved)[1]
    assert hat["pitch"] == "fixed" and hat["cells"] == HAT["cells"]
    assert "cell_note" not in hat


def test_set_note_on_an_off_step_turns_it_on_as_one_undo_step(tmp_path):
    proj = _proj(tmp_path)
    g, saved = _grid(tmp_path, proj, [_set_note(0, "A2")])
    assert g["on"][1][0] and g["notes"][1][0] == 45
    assert _lanes(saved)[1]["cells"] == "x." + HAT["cells"][2:]
    _, saved = _script(tmp_path, proj, [_set_note(0, "A2"), {"op": "undo"}])
    hat = _lanes(saved)[1]
    assert hat["cells"] == HAT["cells"] and hat["pitch"] == "fixed"


def test_set_note_is_offered_only_on_a_step(tmp_path):
    proj = _proj(tmp_path)
    results, _ = _script(
        tmp_path,
        proj,
        [
            {"op": "lane_menu", "id": "seq", "lane": 1},
            {"op": "lane_menu", "id": "seq", "lane": 1, "step": 4},
        ],
    )
    texts = [[i["text"] for i in r["items"]] for r in results]
    assert not any(t.startswith("Edit Step") for t in texts[0])
    assert texts[1][0] == "Edit Step 5..."


@pytest.mark.parametrize("text", ["0", "128", "", "-5", "1e2", "abc"])
def test_edit_step_rejects_a_velocity_out_of_range(tmp_path, text):
    proj = _proj(tmp_path)
    results, saved = _script(
        tmp_path, proj, [_set_note(2, "C3", velocity=text)], ok=False
    )
    assert results[0]["error"] == "invalid fields for Edit Step"
    assert _lanes(saved)[1] == _lanes(_script(tmp_path, proj, [])[1])[1]


def _grid_keys(*keys):
    return [
        {"op": "select", "ids": ["seq"]},
        {"op": "key", "key": "return"},  # enters the grid
        *({"op": "key", "key": k} for k in keys),
    ]


def test_return_in_the_grid_opens_the_step_editor_at_the_cursor(tmp_path):
    proj = _proj(tmp_path)
    ops = [
        *_grid_keys("cursor down", "cursor right", "cursor right", "return"),
        {"op": "step_editor"},
        {"op": "step_editor", "note": "Eb3", "velocity": "64"},
        {"op": "step_editor"},
        {"op": "grid", "id": "seq"},
    ]
    results, saved = _script(tmp_path, proj, ops)
    opened, applied, after, g = results[-4:]
    # Prefilled with the hat's step 3: F#2, its velocity.
    assert opened["open"] and opened["note"] == "F#2"
    assert opened["velocity"] == str(_grid(tmp_path, proj)[0]["velocity"][1][2])
    assert applied["ok"] and not after["open"]
    assert g["notes"][1][2] == 51 and g["velocity"][1][2] == 64
    assert g["notes"][1][6] == 42  # other steps keep F#2
    # One undo step for both values.
    _, saved = _script(tmp_path, proj, [*ops[:-3], ops[-3], {"op": "undo"}])
    assert _lanes(saved)[1] == _lanes(_script(tmp_path, proj, [])[1])[1]


def test_step_editor_keeps_bad_input_open_and_changes_nothing(tmp_path):
    proj = _proj(tmp_path)
    ops = [
        *_grid_keys("cursor down", "return"),
        {"op": "step_editor", "note": "H2", "velocity": "64"},
    ]
    results, saved = _script(tmp_path, proj, ops, ok=False)
    assert results[-1]["error"] == "invalid note"
    results, saved = _script(
        tmp_path,
        proj,
        [
            *ops[:-1],
            {"op": "step_editor", "note": "C3", "velocity": "200"},
            {"op": "step_editor"},
        ],
        ok=False,
    )
    assert results[-2]["error"] == "invalid velocity"
    assert results[-1]["open"]
    assert _lanes(saved)[1] == _lanes(_script(tmp_path, proj, [])[1])[1]


def test_edit_step_on_an_off_step_turns_it_on(tmp_path):
    proj = _proj(tmp_path)
    results, _ = _script(
        tmp_path,
        proj,
        [
            *_grid_keys("cursor down", "return"),  # hat step 1 is off
            {"op": "step_editor"},
            {"op": "step_editor", "note": "A2", "velocity": "90"},
            {"op": "grid", "id": "seq"},
        ],
    )
    assert results[-3]["velocity"] == "100"  # an off step offers 100
    g = results[-1]
    assert g["on"][1][0] and g["notes"][1][0] == 45 and g["velocity"][1][0] == 90


SEQ = {
    "id": "seq",
    "kind": "sequencer",
    "channel": 3,
    "steps": 16,
    "rhythm": "euclidean",
    "hits": 5,
    "rotate": 2,
    "root": 45,
    "scale": "minor",
    "seed": 7,
}


def _seq_proj(tmp_path):
    doc = {
        "minihost_project_version": 1,
        "sample_rate": 48000,
        "block_size": 512,
        "nodes": [
            SEQ,
            {"id": "mo", "kind": "midi_output"},
            {"id": "spk", "kind": "device_output", "channels": 2},
        ],
        "edges": [{"src": "seq", "dst": "mo", "kind": "midi"}],
        "layout": {"seq": {"x": 120, "y": 80}, "mo": {"x": 500, "y": 80}},
    }
    proj = tmp_path / "p.json"
    proj.write_text(json.dumps(doc))
    return proj


def test_convert_sequencer_keeps_its_notes_cables_and_place(tmp_path):
    proj = _seq_proj(tmp_path)
    _, before = _script(tmp_path, proj, [])
    seq = next(n for n in before["nodes"] if n["id"] == "seq")
    ops = [{"op": "convert_to_step_sequencer", "id": "seq"}]
    g, saved = _grid(tmp_path, proj, ops)
    node = next(n for n in saved["nodes"] if n["id"] == "seq")
    assert node["kind"] == "step_sequencer" and node["channel"] == 3
    expect = {k: v for k, v in seq.items() if k not in ("id", "kind", "channel")}
    assert node["lanes"] == [{"name": "lane 1", **expect}]
    assert saved["edges"] == before["edges"]
    assert saved["layout"]["seq"] == {"x": 120, "y": 80}
    assert sum(g["on"][0]) == 5  # euclidean 5 of 16, drawn in the body
    # One undo restores the sequencer.
    _, undone = _script(tmp_path, proj, [*ops, {"op": "undo"}])
    assert next(n for n in undone["nodes"] if n["id"] == "seq") == seq


def test_convert_refuses_other_kinds(tmp_path):
    results, saved = _script(
        tmp_path,
        _proj(tmp_path),
        [{"op": "convert_to_step_sequencer", "id": "seq"}],
        ok=False,
    )
    assert results[0]["error"] == "seq is not a sequencer"
    assert _lanes(saved)[0]["name"] == "kick"


@pytest.mark.parametrize("dx, dy", [(262, 0), (0, 100), (-200, 0), (262, -30)])
def test_resizing_scales_the_grid_and_keeps_cells_square(tmp_path, dx, dy):
    proj = _proj(tmp_path)
    results, _ = _script(
        tmp_path, proj, [{"op": "bounds"}, {"op": "grid", "id": "seq"}]
    )
    x, y, w, h = results[0]["bounds"]["seq"]
    cell0 = results[1]["cells"][0][0]
    assert cell0[2] == cell0[3] == 28  # scale 1 when no size is saved
    corner = [x + w - 3, y + h - 3]
    drag = {"op": "drag", "from": corner, "to": [corner[0] + dx, corner[1] + dy]}
    results, saved = _script(
        tmp_path, proj, [drag, {"op": "bounds"}, {"op": "grid", "id": "seq"}]
    )
    _, _, w2, h2 = results[1]["bounds"]["seq"]
    g = results[2]
    k = g["cells"][0][0][2] / 28
    assert k != 1
    # Cells square, labels and rows scaled by the same factor.
    for row in g["cells"]:
        for c in row:
            assert abs(c[2] - c[3]) < 1e-3 and abs(c[2] - 28 * k) < 1e-3
    assert abs(g["labels"][0][2] - 76 * k) < 1e-3
    assert abs(g["mute"][0][2] - 12 * k) < 1e-3
    # The node is as tall as the scaled grid: nothing stretches.
    assert abs((h2 - (h - (2 * 28 + 16))) - k * (2 * 28 + 16)) < 0.5
    assert saved["layout"]["seq"]["w"] == w2 and saved["layout"]["seq"]["h"] == h2


def test_adding_a_lane_grows_the_node_by_a_row(tmp_path):
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    add = {"op": "click", "x": _centre(g["add"])[0], "y": _centre(g["add"])[1]}
    results, _ = _script(
        tmp_path,
        proj,
        [{"op": "bounds"}, add, {"op": "bounds"}, {"op": "grid", "id": "seq"}],
    )
    h0, h1 = results[0]["bounds"]["seq"][3], results[2]["bounds"]["seq"][3]
    assert h1 - h0 == 28
    assert all(c[2] == c[3] == 28 for row in results[3]["cells"] for c in row)


LEAD = {
    "name": "lead",
    "steps": 40,
    "rhythm": "steps",
    "cells": "x" * 40,
    "pitch": "fixed",
    "note": 60,
}
PERC = {
    "name": "perc",
    "steps": 12,
    "rhythm": "steps",
    "cells": "",
    "pitch": "fixed",
    "note": 39,
}


def test_a_long_lane_wraps_at_16_steps(tmp_path):
    proj = _proj(tmp_path, KICK, LEAD, PERC)
    results, _ = _script(
        tmp_path, proj, [{"op": "bounds"}, {"op": "grid", "id": "seq"}]
    )
    _, _, w, h = results[0]["bounds"]["seq"]
    g = results[1]
    lead = g["cells"][1]
    x0, y0 = lead[0][0], lead[0][1]
    for j, c in enumerate(lead):
        assert c[2] == c[3] == 28  # scale 1, square
        assert c[0] == x0 + 28 * (j % 16) and c[1] == y0 + 28 * (j // 16)
    # The lane takes 3 rows; the next lane starts under them.
    assert g["cells"][2][0][1] == y0 + 3 * 28
    assert g["labels"][1][3] == 3 * 28
    # Natural size: 16 columns wide, 1 + 3 + 1 rows tall.
    kick_x = g["cells"][0][0][0]
    assert g["cells"][0][15][0] + 28 == kick_x + 16 * 28
    assert h - (5 * 28 + 16) == pytest.approx(
        _script(tmp_path, _proj(tmp_path, KICK), [{"op": "bounds"}])[0][0]["bounds"][
            "seq"
        ][3]
        - (28 + 16)
    )
    assert w == pytest.approx(16 + 76 + 16 * 28)


def test_clicks_reach_wrapped_steps_and_not_past_the_end(tmp_path):
    proj = _proj(tmp_path, KICK, LEAD, PERC)
    g, _ = _grid(tmp_path, proj)
    lead = g["cells"][1]
    g2, _ = _grid(tmp_path, proj, [_click(lead[20])])
    assert not g2["on"][1][20] and sum(g2["on"][1]) == 39
    # Row 3 holds steps 33-40; its column 10 would be step 43.
    x = lead[32][0] + 28 * 10 + 14
    y = lead[32][1] + 14
    results, saved = _script(
        tmp_path,
        proj,
        [{"op": "bounds"}, {"op": "click", "x": x, "y": y}, {"op": "bounds"}],
    )
    assert _lanes(saved)[1]["cells"] == "x" * 40
    assert results[0]["bounds"] == results[2]["bounds"]


def test_up_and_down_move_through_wrapped_rows(tmp_path):
    proj = _proj(tmp_path, KICK, LEAD, PERC)

    def cursor(*keys):
        results, _ = _script(
            tmp_path,
            proj,
            [*_grid_keys(*keys), {"op": "grid", "id": "seq"}],
        )
        return results[-1]["cursor"].split(", on")[0].split(", off")[0]

    assert cursor("cursor down") == "lead, step 1"
    assert cursor("cursor down", "cursor down", "cursor right") == "lead, step 18"
    # Down from the last row goes to the next lane, same column.
    assert cursor(*["cursor down"] * 3, "cursor right", "cursor down") == "perc, step 2"
    assert cursor(*["cursor down"] * 4) == "perc, step 1"
    # Up from perc lands in lead's last row, same column.
    assert cursor(*["cursor down"] * 4, "cursor right", "cursor up") == "lead, step 34"
    assert cursor(*["cursor down"] * 4, "cursor up", "cursor up") == "lead, step 17"


def test_a_drag_erases_across_a_row_break(tmp_path):
    proj = _proj(tmp_path, KICK, LEAD)
    g, _ = _grid(tmp_path, proj)
    lead = g["cells"][1]
    drag = {"op": "drag", "from": _centre(lead[14]), "to": _centre(lead[18])}
    g2, _ = _grid(tmp_path, proj, [drag])
    assert _cells(g2["on"][1]) == "x" * 14 + "." * 5 + "x" * 21


def _sel(g):
    return sorted(tuple(x) for x in g["selected"])


def test_shift_arrows_select_a_range_and_escape_clears_it(tmp_path):
    proj = _proj(tmp_path)
    keys = ["shift + cursor right"] * 3 + ["shift + cursor down"]
    results, _ = _script(
        tmp_path,
        proj,
        [
            *_grid_keys(*keys),
            {"op": "grid", "id": "seq"},
            {"op": "key", "key": "escape"},
            {"op": "grid", "id": "seq"},
            {"op": "key", "key": "escape"},
            {"op": "grid", "id": "seq"},
        ],
    )
    g, cleared, left = results[-5], results[-3], results[-1]
    assert _sel(g) == [(k, j) for k in (0, 1) for j in range(4)]
    assert g["cursor"].startswith("hat, step 4") and "8 steps selected" in g["cursor"]
    assert _sel(cleared) == [] and cleared["cursor"]  # still in the grid
    assert left["cursor"] == ""  # second Escape leaves it


def test_cmd_click_and_drag_select_steps(tmp_path):
    proj = _proj(tmp_path)
    g, _ = _grid(tmp_path, proj)
    c = g["cells"]
    ops = [
        {
            "op": "click",
            "x": _centre(c[0][0])[0],
            "y": _centre(c[0][0])[1],
            "cmd": True,
        },
        {"op": "drag", "from": _centre(c[0][4]), "to": _centre(c[1][6]), "cmd": True},
        {"op": "grid", "id": "seq"},
        {
            "op": "click",
            "x": _centre(c[1][5])[0],
            "y": _centre(c[1][5])[1],
            "cmd": True,
        },
        {"op": "grid", "id": "seq"},
        {"op": "click", "x": _centre(c[1][9])[0], "y": _centre(c[1][9])[1]},
        {"op": "grid", "id": "seq"},
    ]
    results, saved = _script(tmp_path, proj, ops)
    rect = [(k, j) for k in (0, 1) for j in (4, 5, 6)]
    assert _sel(results[2]) == sorted([(0, 0), *rect])
    assert _sel(results[4]) == sorted([(0, 0), *(r for r in rect if r != (1, 5))])
    assert _sel(results[6]) == []  # a plain click drops it
    # Selecting edits nothing.
    lanes = _lanes(_script(tmp_path, proj, ops[:5])[1])
    assert lanes == _lanes(_script(tmp_path, proj, [])[1])


def test_editor_sets_every_selected_step_and_leaves_mixed_fields(tmp_path):
    proj = _proj(tmp_path)
    g0, _ = _grid(tmp_path, proj)
    # Hat steps 2-7: 3, 7 on (F#2, differing velocities), the rest off.
    ops = [
        *_grid_keys(
            "cursor down", "cursor right", *["shift + cursor right"] * 5, "return"
        ),
        {"op": "step_editor"},
        {"op": "step_editor", "note": "", "velocity": "90"},
        {"op": "grid", "id": "seq"},
    ]
    results, saved = _script(tmp_path, proj, ops)
    opened, g = results[-3], results[-1]
    assert opened["note"] == "F#2"  # every step in the range plays F#2
    assert opened["velocity"] == ""  # they differ: "mixed"
    assert all(g["on"][1][j] and g["velocity"][1][j] == 90 for j in range(1, 7))
    assert g["notes"][1][1:7] == [42] * 6  # the blank note field kept each note
    assert g["on"][1][0] == g0["on"][1][0] and g["velocity"][0] == g0["velocity"][0]
    # One undo for all six.
    _, saved = _script(tmp_path, proj, [*ops[:-1], {"op": "undo"}])
    assert _lanes(saved)[1] == _lanes(_script(tmp_path, proj, [])[1])[1]


def test_keys_apply_to_the_selection_as_one_undo_step(tmp_path):
    proj = _proj(tmp_path, BASS)
    g0, _ = _grid(tmp_path, proj)
    select = ["shift + cursor right"] * 7  # all 8 steps
    results, _ = _script(
        tmp_path,
        proj,
        [
            *_grid_keys(*select, "alt + cursor up", "alt + cursor up"),
            {"op": "grid", "id": "seq"},
            {"op": "key", "key": "spacebar"},  # some off: all on
            {"op": "grid", "id": "seq"},
            {"op": "key", "key": "spacebar"},  # all on: all off
            {"op": "grid", "id": "seq"},
            {"op": "undo"},
            {"op": "grid", "id": "seq"},
        ],
    )
    up, all_on, all_off, undone = results[-7], results[-5], results[-3], results[-1]
    assert up["notes"][0] == [n + 2 for n in g0["notes"][0]]
    assert up["on"][0] == g0["on"][0]  # Alt+arrows change values, not on/off
    assert all(all_on["on"][0]) and not any(all_off["on"][0])
    assert undone["on"][0] == all_on["on"][0]


def test_shift_drag_moves_every_selected_note(tmp_path):
    proj = _proj(tmp_path, BASS)
    g0, _ = _grid(tmp_path, proj)
    c = g0["cells"][0]
    on = [j for j in range(8) if g0["on"][0][j]]  # 0, 4, 6
    ops = [
        {"op": "drag", "from": _centre(c[0]), "to": _centre(c[6]), "cmd": True},
        _shift_drag(c[4], 1, -8),  # up 2 semitones, from a selected step
    ]
    g, _ = _grid(tmp_path, proj, ops)
    for j in range(8):
        want = g0["notes"][0][j] + (2 if j in on else 0)
        assert g["notes"][0][j] == want, j
    assert g["on"][0] == g0["on"][0]


def _note(n, v=100):
    return {"op": "midi_note", "note": n, "velocity": v}


def test_midi_notes_fill_steps_and_advance_the_cursor(tmp_path):
    proj = _proj(tmp_path)
    ops = [
        *_grid_keys("cursor down"),  # hat, step 1
        _note(40, 90),
        _note(43, 70),
        _note(47, 127),
        {"op": "grid", "id": "seq"},
    ]
    results, saved = _script(tmp_path, proj, ops)
    assert all(r["handled"] for r in results[-4:-1])
    g = results[-1]
    assert g["on"][1][:3] == [True, True, True]
    assert g["notes"][1][:3] == [40, 43, 47]
    assert g["velocity"][1][:3] == [90, 70, 127]
    assert g["cursor"].startswith("hat, step 4")
    hat = _lanes(saved)[1]
    assert hat["pitch"] == "steps" and hat["cell_note"][:3] == [40, 43, 47]
    # Each note is one undo step.
    _, saved = _script(tmp_path, proj, [*ops[:-1], {"op": "undo"}])
    assert _lanes(saved)[1]["cell_note"][:3] == [40, 43, 42]


def test_midi_note_wraps_at_the_lanes_end(tmp_path):
    proj = _proj(tmp_path, BASS)
    keys = ["cursor left"]  # from step 1 to step 8
    results, _ = _script(
        tmp_path, proj, [*_grid_keys(*keys), _note(50), {"op": "grid", "id": "seq"}]
    )
    g = results[-1]
    assert g["notes"][0][7] == 50 and g["cursor"].startswith("bass, step 1")


def test_midi_note_sets_every_selected_step_and_keeps_the_selection(tmp_path):
    proj = _proj(tmp_path)
    keys = ["cursor down", *["shift + cursor right"] * 3]
    results, _ = _script(
        tmp_path, proj, [*_grid_keys(*keys), _note(38, 64), {"op": "grid", "id": "seq"}]
    )
    g = results[-1]
    assert g["notes"][1][:4] == [38] * 4 and g["velocity"][1][:4] == [64] * 4
    assert all(g["on"][1][:4])
    assert _sel(g) == [(1, j) for j in range(4)]
    assert g["cursor"].startswith("hat, step 4")  # the cursor stays put


def test_midi_note_fills_the_open_step_editor(tmp_path):
    proj = _proj(tmp_path)
    results, saved = _script(
        tmp_path,
        proj,
        [*_grid_keys("cursor down", "return"), _note(51), {"op": "step_editor"}],
    )
    assert results[-1]["open"] and results[-1]["note"] == "D#3"
    # Nothing changes until the editor applies it.
    assert _lanes(saved)[1] == _lanes(_script(tmp_path, proj, [])[1])[1]


def test_midi_notes_are_ignored_outside_the_grid(tmp_path):
    proj = _proj(tmp_path)
    results, saved = _script(
        tmp_path, proj, [{"op": "select", "ids": ["seq"]}, _note(60)]
    )
    assert results[-1]["handled"] is False
    assert _lanes(saved) == _lanes(_script(tmp_path, proj, [])[1])


def test_note_ons_from_the_midi_input_reach_note_entry():
    # Bytes through LiveEngine's input callback: note-ons pass in order,
    # note-offs, velocity-0 note-ons, CC and clock do not.
    res = subprocess.run(
        [str(DESKTOP_BIN), "--note-entry-selftest"],
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert res.returncode == 0, f"stdout:{res.stdout}\nstderr:{res.stderr}"
    assert "note entry selftest: ok" in res.stdout
