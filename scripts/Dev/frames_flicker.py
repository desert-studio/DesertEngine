#!/usr/bin/env python3
"""frames_flicker - where a frame series flickers more than its reference series of the same route, and the strips to open.

  python scripts/Dev/frames_flicker.py DIR REF_DIR --out FOLDER [--frames A-B] [--top K] [--tile PX] [--before DIR]
                                       [--box X0,Y0,X1,Y1]

DIR, REF_DIR: folders of `view_<n>.png` of the same route (route_burst.py), REF_DIR is DLSS. Game frame n of both is the
same pose, so camera motion is the same in both and cancels in the comparison.

The measure (per pixel, luma 0-255) is the one-frame FLASH: how far f[n] stands out from BOTH its neighbours in the
same direction, min(|f[n] - f[n-1]|, |f[n] - f[n+1]|) when the two differences have one sign, else 0. An edge that
passes over a pixel (a walking leg, a turning camera) changes it once and scores 0; a white dot or a stem that is there
for one frame and gone in the next scores its full height. (The second time difference was tried first: its worst
places on FIELD_Barn were the player's legs, not grass.) Two numbers per tile (default 64 px) and frame: `flash`, its mean, and
`sparks`, the percent of pixels more than 64 BRIGHTER than both neighbours (a white dot; the mean hides them: AA-ONE
on the slope under the barn, frames 116-144, flash 5.4 -> 5.1 but sparks 1.32 -> 0.91, DLSS 0.00, which is what the
eye sees on the strip). Both for DIR and for REF_DIR; the EXCESS is DIR minus REF_DIR. It finds WHERE to look - it never says "better": the judgement is the
opened strip beside DLSS (skill desert-engine-look).

Prints: the series' mean excess over --frames, the same per 30-frame window, and the K worst (tile, 8-frame window)
places, strongest first, never two in the same tile within 16 frames. Writes FOLDER/worst_<i>.png for each: rows DIR
(and --before DIR's, the same build before a change) and REF_DIR, 8 consecutive frames, the tile with a 32 px margin
at 1:1 x3. With --before it also prints the excess of the before-series per window and at each worst place.
--box judges one finding's box instead of the whole frame: the box is the only tile, the strips are its worst windows.
"""
import argparse
import os
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import frames_strip  # noqa: E402

WINDOW = 8       # frames of a strip and of a "place"
REPORT_SPAN = 30  # frames of a printed window
MARGIN = 32
SPARK = 64.0   # luma above both neighbours in time that the eye reads as a white dot


def luma(folder, n):
    path = os.path.join(folder, f"view_{n}.png")
    if not os.path.isfile(path):
        sys.exit(f"frames_flicker: no {path}")
    rgb = np.asarray(Image.open(path).convert("RGB"), dtype=np.float32)
    return rgb @ np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)


def tile_scores(folder, first, last, tile, box):
    """(flash, sparks): [frame - first, tile row, tile column]; frames first+1 .. last-1 are filled. With a box the
    box is the one tile."""
    def view(n):
        f = luma(folder, n)
        return f[box[1]:box[3], box[0]:box[2]] if box else f[:f.shape[0] // tile * tile, :f.shape[1] // tile * tile]
    a, b = view(first), view(first + 1)
    th, tw = (a.shape if box else (tile, tile))
    rows, cols = a.shape[0] // th, a.shape[1] // tw
    flash = np.zeros((last - first + 1, rows, cols), dtype=np.float32)
    sparks = np.zeros_like(flash)
    for n in range(first + 1, last):
        c = view(n + 1)
        back, ahead = b - a, b - c
        d = np.where(back * ahead > 0, np.minimum(np.abs(back), np.abs(ahead)), 0.0)
        hot = ((back > SPARK) & (ahead > SPARK)).astype(np.float32) * 100.0
        flash[n - first] = d.reshape(rows, th, cols, tw).mean(axis=(1, 3))
        sparks[n - first] = hot.reshape(rows, th, cols, tw).mean(axis=(1, 3))
        a, b = b, c
    return flash, sparks


def windows(first, last):
    return [(s, min(s + REPORT_SPAN - 1, last)) for s in range(first, last + 1, REPORT_SPAN)]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("dir")
    ap.add_argument("ref")
    ap.add_argument("--out", required=True)
    ap.add_argument("--frames", default="")
    ap.add_argument("--top", type=int, default=6)
    ap.add_argument("--tile", type=int, default=64)
    ap.add_argument("--before", default="")
    ap.add_argument("--box", default="")
    args = ap.parse_args()
    if args.frames:
        first, last = (int(v) for v in args.frames.split("-"))
    else:
        nums = sorted(int(f[5:-4]) for f in os.listdir(args.dir) if f.startswith("view_") and f.endswith(".png"))
        first, last = nums[0], nums[-1]
    whole = [int(v) for v in args.box.split(",")] if args.box else None
    os.makedirs(args.out, exist_ok=True)
    name = lambda d: os.path.basename(os.path.normpath(d))

    score = lambda d: np.stack(tile_scores(d, first, last, args.tile, whole))  # [flash | sparks, frame, row, col]
    ref = score(args.ref)
    mine = score(args.dir)
    old = score(args.before) if args.before else None
    inner = slice(1, last - first)  # the first and the last frame have one neighbour only

    def cell(label, v, cut):
        return f"{label} flash {v[0, cut].mean():6.2f} sparks {v[1, cut].mean():6.3f}%"

    where = f"box {args.box}" if whole else "whole frame"
    print(f"{name(args.dir)} beside {name(args.ref)}, {where}, frames {first}-{last}")
    print("  all      " + "   ".join(cell(l, v, inner) for l, v in (("now", mine), ("before", old), ("ref", ref)) if v is not None))
    for a, b in windows(first, last):
        cut = slice(max(a - first, 1), min(b - first + 1, last - first))
        if cut.start >= cut.stop:
            continue
        print(f"  {a:>3}-{b:<3}  " + "   ".join(cell(l, v, cut) for l, v in (("now", mine), ("before", old), ("ref", ref)) if v is not None))

    # the K worst places: the mean flash excess of a tile over WINDOW consecutive frames
    excess = mine[0] - ref[0]
    count = excess.shape[0] - WINDOW + 1
    run = np.stack([excess[s:s + WINDOW].mean(axis=0) for s in range(1, count - 1)])  # [start - 1, row, col]
    taken = []
    for flat in np.argsort(run, axis=None)[::-1]:
        s, r, c = np.unravel_index(flat, run.shape)
        s += 1
        if any(r == tr and c == tc and abs(s - ts) < 2 * WINDOW for ts, tr, tc in taken):
            continue
        taken.append((s, r, c))
        if len(taken) == args.top:
            break
    height, width = luma(args.dir, first).shape
    for i, (s, r, c) in enumerate(taken):
        box = whole or [max(c * args.tile - MARGIN, 0), max(r * args.tile - MARGIN, 0),
                        min((c + 1) * args.tile + MARGIN, width), min((r + 1) * args.tile + MARGIN, height)]
        frames = list(range(first + s, first + s + WINDOW))
        rows = ([["before", args.before]] if args.before else []) + [[name(args.dir), args.dir], [name(args.ref), args.ref]]
        out = os.path.join(args.out, f"worst_{i}.png")
        frames_strip.strip(out, box, frames, rows, 2 if whole else 3)
        w = slice(s, s + WINDOW)
        note = f"   before {old[0, w, r, c].mean():.2f} / {old[1, w, r, c].mean():.3f}%" if old is not None else ""
        print(f"  worst_{i}: frames {frames[0]}-{frames[-1]} box {','.join(str(v) for v in box)}  flash / sparks: "
              f"now {mine[0, w, r, c].mean():.2f} / {mine[1, w, r, c].mean():.3f}%{note}   "
              f"ref {ref[0, w, r, c].mean():.2f} / {ref[1, w, r, c].mean():.3f}%  {out}")


if __name__ == "__main__":
    main()
