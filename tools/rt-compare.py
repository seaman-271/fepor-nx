#!/usr/bin/env python3
"""Compare frames dumped by the portable runtime (P3 software renderer) with the
reference goldens.

Uses the same comparison as reference/fepor-recomp/tools/regress.py 0.3.5:
resize to 608x448, crop the scene rectangle, downsample 4x, PSNR in dB.

Usage:
  tools/rt-compare.py --frames DIR [--ref out/ref/goldens] [--scenes name,name,...]

Frames may be .ppm (runtime dumps) or .png. Needs numpy and Pillow.
"""
import argparse
import re
import sys
from pathlib import Path

import numpy as np
from PIL import Image

# name -> (rectangle x, y, w, h; lowest PSNR). Keep in step with the upstream scenes.
SCENES = {
    "warning": ((0, 0, 608, 448), 30),
    "title": ((60, 20, 490, 230), 22),
    "difficulty": ((0, 0, 608, 448), 25),
    "prologue-field": ((150, 150, 310, 190), 18),
    "chapter-list": ((0, 0, 608, 448), 25),
    "victory-map": ((228, 110, 357, 270), 20),
}


def psnr(a, b):
    mse = np.mean((a.astype(np.float32) - b.astype(np.float32)) ** 2)
    return 99.0 if mse == 0 else 10 * np.log10(255.0**2 / mse)


def load(path, rect):
    x, y, w, h = rect
    im = Image.open(path).convert("RGB").resize((608, 448)).crop((x, y, x + w, y + h))
    return np.asarray(im.resize((max(w // 4, 1), max(h // 4, 1)), Image.BILINEAR))


def frame_no(path):
    m = re.search(r"(\d+)", path.name)
    return int(m.group(1)) if m else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--frames", type=Path, required=True)
    ap.add_argument("--ref", type=Path, default=Path("out/ref/goldens"))
    ap.add_argument("--scenes", default=",".join(SCENES))
    args = ap.parse_args()
    frames = sorted({p for p in args.frames.iterdir() if p.suffix in (".ppm", ".png")}, key=frame_no)
    if not frames:
        sys.exit(f"no .ppm or .png frames in {args.frames}")
    bad = 0
    compared = 0
    for name in [s.strip() for s in args.scenes.split(",") if s.strip()]:
        if name not in SCENES:
            sys.exit(f"unknown scene {name} (use: {', '.join(SCENES)})")
        rect, need = SCENES[name]
        ref = args.ref / f"{name}.png"
        if not ref.exists():
            print(f"skip {name}: missing {ref}")
            continue
        compared += 1
        want = load(ref, rect)
        best = max((psnr(load(p, rect), want), frame_no(p)) for p in frames)
        ok = best[0] >= need
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}: best {best[0]:.1f} dB at frame {best[1]} (needs {need})")
    if compared == 0:
        sys.exit(f"no reference pictures in {args.ref}: cannot compare any scene (the goldens are git-ignored; see docs/PORT_PLAN.md)")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
