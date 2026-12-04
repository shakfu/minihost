"""LV2 hosting, against gen-dsp fixtures built from cignal kernels.

The fixtures (``projects/test_plugin/gendsp``) are not built with JUCE, and
their output is checked against cignal's CPython models
(``tests/_gendsp/reference.npz``, from ``gendsp/make_reference.py``).
Bundles come from ``MINIHOST_TEST_LV2_FX`` / ``MINIHOST_TEST_LV2_SYNTH``,
else the newest under ``build*/``.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

import minihost

np = pytest.importorskip("numpy")

_REPO_ROOT = Path(__file__).resolve().parent.parent
REF = np.load(Path(__file__).parent / "_gendsp" / "reference.npz")

SR = 48000.0
BLOCK = 512
FRAMES = 4096

# Model (double) against plugin (float build). Measured on macOS arm64,
# clang: 148.6 dB for gigaverb, 108.7 dB for the synth, whose phase
# integrates every rounding of the pitch.
GIGAVERB_MIN_SNR_DB = 120.0
SYNTH_MIN_SNR_DB = 90.0


def _find_lv2(name: str, env_var: str) -> str | None:
    env = os.environ.get(env_var)
    if env:
        return env
    pattern = f"build*/projects/test_plugin/lv2_artefacts/*/{name}.lv2"
    existing = [b for b in _REPO_ROOT.glob(pattern) if (b / "manifest.ttl").is_file()]
    if not existing:
        return None
    return str(max(existing, key=lambda p: p.stat().st_mtime))


LV2_FX = _find_lv2("gigaverb", "MINIHOST_TEST_LV2_FX")
LV2_SYNTH = _find_lv2("synth", "MINIHOST_TEST_LV2_SYNTH")

_BUILD_HINT = "build with -DMINIHOST_BUILD_TEST_PLUGIN=ON (make fixtures)"
requires_fx = pytest.mark.skipif(
    not LV2_FX,
    reason=f"LV2 gigaverb not built; set MINIHOST_TEST_LV2_FX or {_BUILD_HINT}",
)
requires_synth = pytest.mark.skipif(
    not LV2_SYNTH,
    reason=f"LV2 synth not built; set MINIHOST_TEST_LV2_SYNTH or {_BUILD_HINT}",
)

GIGAVERB_PARAMS = [
    "roomsize",
    "revtime",
    "damping",
    "spread",
    "bandwidth",
    "dry",
    "early",
    "tail",
]
P_ROOMSIZE, P_DAMPING = 0, 2


def _snr_db(ref, got) -> float:
    err = np.sum((got.astype(np.float64) - ref) ** 2)
    if err == 0:
        return float("inf")
    return 10 * np.log10(np.sum(ref.astype(np.float64) ** 2) / err)


def _open_fx() -> minihost.Plugin:
    return minihost.Plugin(
        LV2_FX, sample_rate=SR, max_block_size=BLOCK, in_channels=1, out_channels=2
    )


def _open_synth() -> minihost.Plugin:
    return minihost.Plugin(
        LV2_SYNTH, sample_rate=SR, max_block_size=BLOCK, in_channels=0, out_channels=1
    )


def _impulse_response(plugin: minihost.Plugin, block: int = BLOCK) -> np.ndarray:
    x = np.zeros((1, FRAMES), dtype=np.float32)
    x[0, 0] = 1.0
    y = np.zeros((2, FRAMES), dtype=np.float32)
    for start in range(0, FRAMES, block):
        out = np.zeros((2, block), dtype=np.float32)
        plugin.process(np.ascontiguousarray(x[:, start : start + block]), out)
        y[:, start : start + block] = out
    return y


def _round_trip(process_first: bool) -> minihost.Plugin:
    a = _open_fx()
    a.set_param(P_ROOMSIZE, 0.5)  # 25.5 m
    a.set_param(P_DAMPING, 0.25)
    if process_first:
        a.process(np.zeros((1, BLOCK), np.float32), np.zeros((2, BLOCK), np.float32))
    b = _open_fx()
    b.set_state(a.get_state())
    return b


# -- gigaverb ----------------------------------------------------------


@requires_fx
def test_fx_reports_its_layout_and_parameters():
    p = _open_fx()
    assert (p.num_params, p.latency_samples) == (len(GIGAVERB_PARAMS), 0)
    assert [p.get_param_info(i)["name"] for i in range(p.num_params)] == GIGAVERB_PARAMS


@requires_fx
def test_fx_default_impulse_response_matches_the_model():
    y = _impulse_response(_open_fx())
    assert _snr_db(REF["gigaverb_default"], y) >= GIGAVERB_MIN_SNR_DB


@requires_fx
def test_fx_parameter_changes_reach_the_kernel():
    p = _open_fx()
    p.set_param(P_ROOMSIZE, 0.5)
    p.set_param(P_DAMPING, 0.25)
    y = _impulse_response(p)
    assert _snr_db(REF["gigaverb_set"], y) >= GIGAVERB_MIN_SNR_DB


@requires_fx
def test_fx_output_does_not_depend_on_block_size():
    a = _impulse_response(_open_fx(), 512)
    assert np.array_equal(a, _impulse_response(_open_fx(), 64))


@requires_fx
def test_fx_state_round_trips_between_instances():
    b = _round_trip(process_first=True)
    assert (b.get_param(P_ROOMSIZE), b.get_param(P_DAMPING)) == pytest.approx(
        (0.5, 0.25)
    )
    assert _snr_db(REF["gigaverb_set"], _impulse_response(b)) >= GIGAVERB_MIN_SNR_DB


@requires_fx
def test_fx_state_includes_a_change_not_yet_processed():
    b = _round_trip(process_first=False)
    assert (b.get_param(P_ROOMSIZE), b.get_param(P_DAMPING)) == pytest.approx(
        (0.5, 0.25)
    )


@requires_fx
def test_fx_reset_clears_the_tail():
    p = _open_fx()
    first = _impulse_response(p)
    p.reset()
    assert np.array_equal(_impulse_response(p), first)


@requires_fx
def test_fx_reset_keeps_a_parameter_not_yet_processed():
    p = _open_fx()
    p.set_param(P_ROOMSIZE, 0.5)
    p.set_param(P_DAMPING, 0.25)
    p.reset()
    assert _snr_db(REF["gigaverb_set"], _impulse_response(p)) >= GIGAVERB_MIN_SNR_DB


# -- two builds of one plugin URI ---------------------------------------
# A shared format manager keeps one lilv world, which ignores a second bundle
# declaring a URI it already holds; minihost retries it in a private world.

P_DRY = 5


def _two_builds(tmp_path: Path) -> tuple[str, str]:
    """Copies of gigaverb in two folders; the second's ``dry`` defaults to 0.5."""
    a, b = tmp_path / "a" / "gigaverb.lv2", tmp_path / "b" / "gigaverb.lv2"
    shutil.copytree(LV2_FX, a)
    shutil.copytree(LV2_FX, b)
    ttl = b / "gigaverb.ttl"
    old = 'lv2:symbol "dry" ;\n        lv2:name "dry" ;\n        lv2:default 1.0 ;'
    text = ttl.read_text()
    assert text.count(old) == 1
    ttl.write_text(text.replace(old, old.replace("1.0", "0.5")))
    return str(a), str(b)


@requires_fx
def test_session_loads_two_bundles_with_one_uri(tmp_path):
    a_path, b_path = _two_builds(tmp_path)
    s = minihost.Session()
    s.probe(a_path)
    s.probe(b_path)
    kw = dict(sample_rate=SR, max_block_size=BLOCK, in_channels=1, out_channels=2)
    a = s.open(a_path, **kw)
    b = s.open(b_path, **kw)
    assert (a.get_param(P_DRY), b.get_param(P_DRY)) == pytest.approx((1.0, 0.5))
    # A reset rebuilds the instance; a's must still come from a's bundle.
    a.reset()
    assert a.get_param(P_DRY) == pytest.approx(1.0)
    assert _snr_db(REF["gigaverb_default"], _impulse_response(a)) >= GIGAVERB_MIN_SNR_DB


@requires_fx
def test_scans_list_two_bundles_with_one_uri(tmp_path):
    expected = sorted(_two_builds(tmp_path))
    for scan in (minihost.scan_directory, minihost.Session().scan_directory):
        assert sorted(d["path"] for d in scan(str(tmp_path))) == expected


def _in_fresh_process(code: str, **names) -> object:
    """Run `code` in a new interpreter, whose process-wide LV2 world is empty."""
    header = "import json\nimport minihost\n" + "".join(
        f"{k} = {v!r}\n" for k, v in names.items()
    )
    r = subprocess.run(
        [sys.executable, "-c", header + code],
        capture_output=True,
        text=True,
        timeout=120,
    )
    assert r.returncode == 0, r.stderr
    return json.loads(r.stdout.strip().splitlines()[-1])


TAKEOVER = """
import ctypes, os, sys

def loaded():
    if sys.platform == "darwin":
        dyld = ctypes.CDLL(None)
        dyld._dyld_get_image_name.restype = ctypes.c_char_p
        names = (dyld._dyld_get_image_name(i) for i in range(dyld._dyld_image_count()))
        return {os.path.realpath(n.decode()) for n in names}
    with open("/proc/self/maps") as maps:
        return {os.path.realpath(line.split()[-1]) for line in maps if "/" in line}

s = minihost.Session()
open_, probe = (minihost.Plugin, minihost.probe) if VIA == "one_shot" else (s.open, s.probe)
a = open_(A, sample_rate=48000, max_block_size=512, in_channels=1, out_channels=2)
before = A_BIN in loaded()
probe(B)
a.reset()
print(json.dumps([before, B_BIN in loaded()]))
"""


@requires_fx
@pytest.mark.parametrize("via", ["one_shot", "session"])
def test_newer_bundle_does_not_take_over_an_open_instance(tmp_path, via):
    # lilv replaced a loaded plugin with a higher-version bundle of its URI and
    # reused its plugin object, so the open instance's reset loaded b's binary.
    # Probing b reads only its ttl, so only that swap loads b's binary.
    a_path, b_path = _two_builds(tmp_path)
    manifest = Path(b_path) / "manifest.ttl"
    old = "    a lv2:Plugin ;\n"
    text = manifest.read_text()
    assert text.count(old) == 1
    manifest.write_text(
        text.replace(old, old + "    lv2:minorVersion 2 ;\n    lv2:microVersion 0 ;\n")
    )
    (a_bin,) = (
        os.path.realpath(p)
        for p in Path(a_path).glob("gigaverb.*")
        if p.suffix != ".ttl"
    )
    (b_bin,) = (
        os.path.realpath(p)
        for p in Path(b_path).glob("gigaverb.*")
        if p.suffix != ".ttl"
    )
    result = _in_fresh_process(
        TAKEOVER, VIA=via, A=a_path, B=b_path, A_BIN=a_bin, B_BIN=b_bin
    )
    assert result == [True, False]


MERGE = """
probe = minihost.probe if VIA == "one_shot" else minihost.Session().probe
print(json.dumps([probe(p)["vendor"] for p in (A, B, A)]))
"""


@requires_fx
@pytest.mark.parametrize("via", ["one_shot", "session"])
def test_duplicate_bundle_data_stays_out_of_the_first(tmp_path, via):
    # lilv kept an ignored duplicate's triples; reloading the first plugin then
    # read the duplicate's rdfs:seeAlso files as its own. Only b names a maintainer.
    a_path, b_path = _two_builds(tmp_path)
    ttl = Path(b_path) / "gigaverb.ttl"
    old = '    doap:name "gigaverb" ;\n'
    text = ttl.read_text()
    assert text.count(old) == 1
    ttl.write_text(
        text.replace(
            old,
            old
            + '    doap:maintainer [ <http://xmlns.com/foaf/0.1/name> "duplicate" ] ;\n',
        )
    )
    assert _in_fresh_process(MERGE, VIA=via, A=a_path, B=b_path) == [
        "",
        "duplicate",
        "",
    ]


@requires_fx
def test_one_shot_probes_two_bundles_with_one_uri(tmp_path):
    # One-shot probes share one lilv world per process.
    for path in _two_builds(tmp_path):
        assert minihost.probe(path)["name"] == "gigaverb"


@requires_fx
@pytest.mark.parametrize("probe", ["one_shot", "session"])
def test_probe_sees_a_bundle_rebuilt_in_place(tmp_path, probe):
    # lilv reads a plugin's data once; a shared world must not serve the old data.
    bundle = tmp_path / "gigaverb.lv2"
    shutil.copytree(LV2_FX, bundle)
    fn = minihost.probe if probe == "one_shot" else minihost.Session().probe
    assert fn(str(bundle))["name"] == "gigaverb"
    ttl = bundle / "gigaverb.ttl"
    ttl.write_text(
        ttl.read_text().replace('doap:name "gigaverb"', 'doap:name "rebuilt"')
    )
    later = ttl.stat().st_mtime + 10
    os.utime(ttl, (later, later))
    assert fn(str(bundle))["name"] == "rebuilt"


@requires_fx
@pytest.mark.parametrize("via", ["one_shot", "session"])
def test_open_of_a_rebuilt_binary_fails_while_the_old_is_open(tmp_path, via):
    # dlopen of the same path returns the image already loaded, so the new open
    # would run the old code.
    bundle = tmp_path / "gigaverb.lv2"
    shutil.copytree(LV2_FX, bundle)
    s = minihost.Session()
    open_ = minihost.Plugin if via == "one_shot" else s.open

    def load():
        return open_(
            str(bundle),
            sample_rate=SR,
            max_block_size=BLOCK,
            in_channels=1,
            out_channels=2,
        )

    def touch_later(path: Path):
        later = path.stat().st_mtime + 10
        os.utime(path, (later, later))

    a, b = load(), load()
    ttl = bundle / "gigaverb.ttl"  # a data-only change is no rebuild
    ttl.write_text(
        ttl.read_text().replace('doap:name "gigaverb"', 'doap:name "edited"')
    )
    touch_later(ttl)
    load().close()
    (binary,) = (p for p in bundle.iterdir() if p.suffix != ".ttl")
    new = binary.with_name(binary.name + ".new")
    shutil.copy2(binary, new)
    touch_later(new)
    os.replace(new, binary)
    with pytest.raises(RuntimeError, match=r"binary changed while 2 instance"):
        load()
    a.close()
    with pytest.raises(RuntimeError, match=r"binary changed while 1 instance"):
        load()
    b.close()
    load().close()


# -- synth -------------------------------------------------------------

# Mirrors SYNTH_EVENTS in make_reference.py, at offset 0: the wrapper
# applies a block's events before rendering it, whatever their offset.
SYNTH_MIDI = {
    0: [(0, 0x90, 60, 100)],
    1: [(0, 0x90, 67, 80)],
    4: [(0, 0x80, 60, 0)],
}


@requires_fx
@requires_synth
def test_scan_directory_finds_lv2_bundles():
    # mh_scan_directory builds the LV2 format only when it lists a .lv2 bundle.
    found = minihost.scan_directory(str(Path(LV2_FX).parent))
    assert {"gigaverb", "synth"} <= {d["name"] for d in found}


@requires_synth
def test_synth_probes_as_an_instrument():
    # lv2:InstrumentPlugin is a GeneratorPlugin only through lv2core, which
    # JUCE embeds; see MINIHOST_LV2_CLASSES in scripts/download_juce.py.
    assert minihost.probe(LV2_SYNTH)["accepts_midi"]


@requires_fx
def test_effect_does_not_probe_as_an_instrument():
    assert not minihost.probe(LV2_FX)["accepts_midi"]


@requires_synth
def test_synth_renders_notes_as_the_model_does():
    p = _open_synth()
    assert p.accepts_midi
    silent_in = np.zeros((0, BLOCK), dtype=np.float32)
    y = np.zeros((1, FRAMES), dtype=np.float32)
    for block in range(FRAMES // BLOCK):
        out = np.zeros((1, BLOCK), dtype=np.float32)
        p.process_midi(silent_in, out, SYNTH_MIDI.get(block, []))
        y[:, block * BLOCK : (block + 1) * BLOCK] = out
    assert _snr_db(REF["synth"], y) >= SYNTH_MIN_SNR_DB


@requires_synth
def test_synth_is_silent_without_notes():
    out = np.ones((1, BLOCK), dtype=np.float32)
    _open_synth().process(np.zeros((0, BLOCK), dtype=np.float32), out)
    assert not out.any()
