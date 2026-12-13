#!/usr/bin/env python3
"""Adds an in-between sequence to an HD pack (see HdRenderer::sequence_image).

  sequence.py PACK_DIR NAME SPEC.json FRAMES_DIR [--step 3]

SPEC.json describes the animation as the game plays it:
  canvas_ox, canvas_oy, w, h   the frames' canvas, in original pixels, relative to the
                               sprite anchor (top-left = anchor + (ox, oy), as index.txt)
  sprite[i].chiave_pack        pack key (index.txt first column) of the game's sprite i
  sequenza_gioco[]             runs {frame_gioco, durata, sprite}: which sprite the game
                               draws on each displayed frame
  loop (optional)              true for a looping animation (the idle stance)
FRAMES_DIR holds the in-betweens as RGBA PNGs f000.png, f001.png ... at 4x the canvas,
`--step` video frames per displayed game frame (frame t of the game uses f{t*step}).
Writes PACK_DIR/seq_NAME_TT.ki4 and replaces NAME's lines in PACK_DIR/sequences.txt.
"""
import argparse
import json
import os
import struct
import zlib

import numpy as np
from PIL import Image

SCALE = 4


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("pack"); ap.add_argument("name"); ap.add_argument("spec"); ap.add_argument("frames")
    ap.add_argument("--step", type=int, default=3)
    a = ap.parse_args()
    spec = json.load(open(a.spec))
    keys = []
    for run in spec["sequenza_gioco"]:
        keys += [spec["sprite"][run["sprite"]]["chiave_pack"]] * run["durata"]
    ox, oy, w, h = spec["canvas_ox"], spec["canvas_oy"], spec["w"], spec["h"]
    lines = []
    for t, key in enumerate(keys):
        im = Image.open(os.path.join(a.frames, f"f{t * a.step:03d}.png")).convert("RGBA")
        if im.size != (w * SCALE, h * SCALE):
            im = im.resize((w * SCALE, h * SCALE), Image.LANCZOS)
        px = np.asarray(im).astype(np.uint32)
        argb = (px[..., 3] << 24) | (px[..., 0] << 16) | (px[..., 1] << 8) | px[..., 2]
        data = zlib.compress(argb.astype("<u4").tobytes(), 6)
        image = f"seq_{a.name}_{t:02d}"
        with open(os.path.join(a.pack, image + ".ki4"), "wb") as f:
            f.write(b"KIHD" + struct.pack("<III", w * SCALE, h * SCALE, len(data)) + data)
        lines.append(f"{a.name} {t} {key} {image} {ox} {oy} {w} {h}{' loop' if spec.get('loop') else ''}\n")
    path = os.path.join(a.pack, "sequences.txt")
    old = [l for l in open(path)] if os.path.exists(path) else []
    with open(path, "w") as f:
        f.writelines([l for l in old if l.split()[:1] != [a.name]] + lines)
    print(a.name, len(keys), "frames")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
