"""Every frame of a run's burst series, checked for motion defects before a clip goes to the owner.

usage: python .claude/tools/clip_check.py <run folder> [stem ...]
Per series: tile flicker (16x7 tiles, |luminance - 9-frame moving average|: p99, max and the frames over 0.03)
and sparkles (pixels brighter than both neighbour frames by > 0.15, per frame: median, max). The lead reads
these numbers and the worst frames before sending a clip; a number over the bar is a defect to report.
"""
import re, sys
from pathlib import Path
import numpy as np
from PIL import Image

def load(run, stem):
    files = sorted((int(re.fullmatch(rf"{re.escape(stem)}_(\d+)\.png", p.name).group(1)), p)
                   for p in run.glob(f"{stem}_*.png") if re.fullmatch(rf"{re.escape(stem)}_(\d+)\.png", p.name))
    return np.stack([np.asarray(Image.open(p).convert("L").resize((448, 168)), dtype=np.float32) / 255
                     for _, p in files])

def check(run, stem):
    L = load(run, stem)
    n = len(L)
    if n < 9:
        print(f"[clip_check] {stem}: {n} frames, too few"); return
    T = L.reshape(n, 7, 24, 16, 28).mean((2, 4))
    pad = np.pad(T, ((4, 4), (0, 0), (0, 0)), mode="edge")
    dev = abs(T - np.stack([pad[i:i + 9].mean(0) for i in range(n)]))
    per = dev.max((1, 2))
    sp = ((L[1:-1] - np.maximum(L[:-2], L[2:])) > 0.15).sum((1, 2))
    bad = [int(i) for i in np.where(per > 0.03)[0]]
    print(f"[clip_check] {stem}: {n} frames; tile flicker p99 {np.percentile(dev, 99):.4f} max {dev.max():.4f} "
          f"(frame {int(dev.reshape(n, -1).max(1).argmax())}); frames over 0.03: {len(bad)} {bad[:8]}; "
          f"sparkle median {int(np.median(sp))} max {int(sp.max())} (frame {int(sp.argmax()) + 1}); "
          f"frames with > 50 sparkles: {int((sp > 50).sum())} of {n - 2} - shimmer, tiles average it out")

def main(argv):
    if not argv:
        print(__doc__); return 2
    run = Path(argv[0])
    stems = argv[1:] or sorted({m.group(1) for p in run.glob("*_*.png") if (m := re.fullmatch(r"(.+)_\d+\.png", p.name))})
    for s in stems:
        check(run, s)
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
