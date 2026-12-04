"""Render tests/_gendsp/reference.npz from cignal's CPython models.

Run in a cignal checkout's environment, not minihost's:

    uv run --project ../cignal python projects/test_plugin/gendsp/make_reference.py \
        ../cignal tests/_gendsp/reference.npz

The models run in double precision; the plugins run the float build of the
same kernels, so tests compare by SNR, not bit for bit.
"""

import importlib.util
import sys
from pathlib import Path

import numpy as np

SR = 48000
BLOCK = 512
FRAMES = 4096


def load(cignal: Path, name: str):
    path = cignal / "tests" / "fixtures" / f"{name}.py"
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def gigaverb_ir(mod, **params) -> np.ndarray:
    k = mod.Gigaverb(sample_rate=SR)
    for name, value in params.items():
        k.set_param(name, value)
    out = []
    for start in range(0, FRAMES, BLOCK):
        x = [0.0] * BLOCK
        if start == 0:
            x[0] = 1.0
        out.append(np.array(k.process([x], BLOCK)))
    return np.concatenate(out, axis=1)


# Events land at block starts: the LV2 wrapper ignores atom event times.
SYNTH_EVENTS = {
    0: [("note", 60, 100)],
    1: [("note", 67, 80)],
    4: [("off", 60)],
}


def synth(mod) -> np.ndarray:
    k = mod.Synth(sample_rate=SR)
    out = []
    for block in range(FRAMES // BLOCK):
        for ev in SYNTH_EVENTS.get(block, []):
            if ev[0] == "note":
                # The wrapper passes velocity / 127 as a float.
                k.event("note", ev[1], float(np.float32(ev[2]) / np.float32(127)))
            else:
                k.event("off", ev[1])
        out.append(np.array(k.process([], BLOCK)))
    return np.concatenate(out, axis=1)


def main() -> None:
    cignal, dest = Path(sys.argv[1]), Path(sys.argv[2])
    gv = load(cignal, "gigaverb")
    np.savez_compressed(
        dest,
        gigaverb_default=gigaverb_ir(gv).astype(np.float32),
        # Normalized 0.5 and 0.25 map to these exactly in float.
        gigaverb_set=gigaverb_ir(gv, roomsize=25.5, damping=0.25).astype(np.float32),
        synth=synth(load(cignal, "synth")).astype(np.float32),
    )


if __name__ == "__main__":
    main()
