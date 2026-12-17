#!/usr/bin/env python3
"""frames_strip - a finding's box over consecutive frames, one row per series, so flicker is seen in one opened image.

  python scripts/Dev/frames_strip.py OUT.png X0,Y0,X1,Y1 FRAMES DIR [DIR...] [--zoom N]

FRAMES: `220-227` or `116,120,124`. DIR: a folder of `view_<n>.png` (route_burst.py's output), optionally `LABEL=DIR`.
Rows are the DIRs in order (put DLSS last: it is the reference), columns the frames, crops at 1:1 scaled by --zoom with
nearest-neighbour (default 3). A thin stem that is a whole stroke in one column and a dot in the next is the flicker.
"""
import argparse
import os
import sys

from PIL import Image, ImageDraw


def frame_list(text):
    out = []
    for part in text.split(","):
        if "-" in part:
            a, b = part.split("-")
            out += list(range(int(a), int(b) + 1))
        else:
            out.append(int(part))
    return out


def strip(out, box, frames, rows, zoom=3):
    """rows: [[label, folder], ...]; writes the sheet and returns its size."""
    w, h, gap, head = (box[2] - box[0]) * zoom, (box[3] - box[1]) * zoom, 2, 12
    sheet = Image.new("RGB", (len(frames) * (w + gap), len(rows) * (h + gap + head)), (40, 40, 40))
    draw = ImageDraw.Draw(sheet)
    for r, (label, folder) in enumerate(rows):
        for c, n in enumerate(frames):
            path = os.path.join(folder, f"view_{n}.png")
            if not os.path.isfile(path):
                sys.exit(f"frames_strip: no {path}")
            tile = Image.open(path).convert("RGB").crop(box).resize((w, h), Image.NEAREST)
            x, y = c * (w + gap), r * (h + gap + head)
            draw.text((x + 2, y), f"{label} {n}", fill=(230, 230, 230))
            sheet.paste(tile, (x, y + head))
    sheet.save(out)
    return sheet.size


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("out")
    ap.add_argument("box")
    ap.add_argument("frames")
    ap.add_argument("dirs", nargs="+")
    ap.add_argument("--zoom", type=int, default=3)
    args = ap.parse_args()
    box = [int(v) for v in args.box.split(",")]
    frames = frame_list(args.frames)
    rows = [d.split("=", 1) if "=" in d and not os.path.isdir(d) else [os.path.basename(os.path.normpath(d)), d] for d in args.dirs]
    size = strip(args.out, box, frames, rows, args.zoom)
    print(f"{args.out}  {size[0]}x{size[1]}  rows: {', '.join(l for l, _ in rows)}  frames: {frames[0]}..{frames[-1]}")


if __name__ == "__main__":
    main()
