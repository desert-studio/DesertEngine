#!/usr/bin/env python3
"""frames_triage.py RUN_DIR [REF_DIR] [--floor F] [--hdr-floor H] [--region x0,y0,x1,y1] — which frames to open.

One line per PNG or PFM of RUN_DIR, numbers only, no image is shown:
  black      the frame's mean brightness is under 2/255 (a PFM: no light at all) - a failed capture, FAIL unopened;
  pair       NAME_a / NAME_b of the same run: the difference between the two;
  ref        the same file name in REF_DIR (an accepted run): the difference against it.
The difference of a PNG is mean and max |delta| (0-255); of a PFM (linear radiance, `shot-viewport --hdr`) it is
mean |a-b| as a percentage of the second frame's mean (hdr_delta, the unit frames_metric's hdr- metrics print),
over --region (fractions of the width and height from the top-left; default the whole frame).
Verdict per frame: «same» = its reference (else its pair) is at or under the floor (a PNG's mean |delta| <= F,
default 0.5; a PFM's percentage <= H, default 0.3), «LOOK» = it differs, has no comparison, or is black. Only «LOOK»
frames are opened; a «same» frame inherits the reference's verdict (without REF_DIR, the _b of an equal pair inherits
its _a's). Exit 0 always when it could read the frames, 2 when it cannot compare.
Needs numpy and Pillow (DESERT_PYLIB may name a directory holding them, as for frames_compare.py).
"""
import os
import sys

if os.environ.get("DESERT_PYLIB"):
    sys.path.insert(0, os.environ["DESERT_PYLIB"])
try:
    import numpy as np
    from PIL import Image
except ImportError as e:
    print(f"frames_triage: {e}; install numpy+Pillow or point DESERT_PYLIB at a directory holding them")
    sys.exit(2)


def load(path):
    return np.asarray(Image.open(path).convert("RGB")).astype(np.int16)


def delta(a, b):
    if a.shape != b.shape:
        return None
    d = np.abs(a - b)
    return float(d.mean()), int(d.max())


def load_pfm(path):
    """A Portable Float Map as float64 RGB, top row first (the file stores the bottom row first; the scale's sign
    is the byte order, negative = little endian). Raises ValueError naming what is wrong with the file."""
    with open(path, "rb") as f:
        kind = f.readline().strip()
        if kind not in (b"PF", b"Pf"):
            raise ValueError(f"{path} is not a PFM (header {kind[:8]!r})")
        dims = f.readline().split()
        while len(dims) < 2:
            more = f.readline()
            if not more:
                raise ValueError(f"{path}: the PFM header has no size")
            dims += more.split()
        width, height = int(dims[0]), int(dims[1])
        scale = float(f.readline())
        channels = 3 if kind == b"PF" else 1
        data = np.frombuffer(f.read(), dtype="<f4" if scale < 0 else ">f4")
    if data.size != width * height * channels:
        raise ValueError(f"{path} holds {data.size} floats, {width}x{height}x{channels} were announced")
    img = data.reshape(height, width, channels)[::-1].astype(np.float64)
    return img if channels == 3 else np.repeat(img, 3, axis=2)


def parse_region(text):
    """`x0,y0,x1,y1` in fractions of the width and height from the top-left, 0 <= x0 < x1 <= 1 (same for y)."""
    try:
        x0, y0, x1, y1 = (float(v) for v in text.split(","))
    except ValueError:
        raise ValueError(f"region «{text}» is not x0,y0,x1,y1")
    if not (0.0 <= x0 < x1 <= 1.0 and 0.0 <= y0 < y1 <= 1.0):
        raise ValueError(f"region «{text}» is not inside 0..1 with x0 < x1 and y0 < y1")
    return x0, y0, x1, y1


def crop(img, region):
    if region is None:
        return img
    h, w = img.shape[:2]
    x0, y0, x1, y1 = region
    r0, c0 = int(y0 * h), int(x0 * w)
    return img[r0:max(int(round(y1 * h)), r0 + 1), c0:max(int(round(x1 * w)), c0 + 1)]


def hdr_delta(a, b, region=None):
    """Mean |a-b| over the region as a percentage of b's mean there; None when the sizes differ. Raises ValueError
    when b holds no light (a percentage of nothing)."""
    if a.shape != b.shape:
        return None
    a, b = crop(a, region), crop(b, region)
    base = float(b.mean())
    if not base > 0.0:
        raise ValueError("the second frame holds no light in the region; a percentage of it means nothing")
    return 100.0 * float(np.abs(a - b).mean()) / base


def main(argv):
    opts = {"--floor": "0.5", "--hdr-floor": "0.3", "--region": ""}
    for name in opts:
        if name in argv:
            i = argv.index(name)
            if i + 1 >= len(argv):
                print(f"frames_triage: {name} needs a value")
                return 2
            opts[name] = argv[i + 1]
            argv = argv[:i] + argv[i + 2:]
    if not argv or len(argv) > 2 or not os.path.isdir(argv[0]):
        print(__doc__.strip().splitlines()[0])
        return 2
    try:
        region = parse_region(opts["--region"]) if opts["--region"] else None
    except ValueError as e:
        print(f"frames_triage: {e}")
        return 2
    floors = {".png": float(opts["--floor"]), ".pfm": float(opts["--hdr-floor"])}
    run, ref = argv[0], (argv[1] if len(argv) == 2 else None)
    names = sorted(n for n in os.listdir(run) if n.lower().endswith((".png", ".pfm")))
    if not names:
        print(f"frames_triage: no PNG or PFM in {run}")
        return 2

    def read(path):
        return load_pfm(path) if path.lower().endswith(".pfm") else load(path)

    def compare(n, a, b):
        """(differs, text) of frame n against b."""
        if n.lower().endswith(".pfm"):
            try:
                d = hdr_delta(a, b, region)
            except ValueError as e:
                return True, str(e)
            return (True, "size differs") if d is None else (d > floors[".pfm"], f"{d:.3f}%")
        d = delta(a, b)
        return (True, "size differs") if d is None else (d[0] > floors[".png"], f"{d[0]:.2f}/{d[1]}")

    try:
        frames = {n: read(os.path.join(run, n)) for n in names}
    except ValueError as e:
        print(f"frames_triage: {e}")
        return 2
    look = 0
    for n in names:
        img, parts, differs = frames[n], [], False
        ext = n[-4:].lower()
        black = float(img.mean()) < 2.0 if ext == ".png" else not float(img.mean()) > 0.0
        stem = n[:-4]
        if stem.endswith(("_a", "_b")):
            other = stem[:-1] + ("b" if stem.endswith("_a") else "a") + n[-4:]
            if other in frames:
                d, text = compare(n, img, frames[other])
                parts.append(f"pair {text}")
                differs |= d
        if ref and os.path.exists(os.path.join(ref, n)):  # the accepted frame decides: its pair was judged with it
            try:
                d, text = compare(n, img, read(os.path.join(ref, n)))
            except ValueError as e:
                d, text = True, str(e)
            parts.append(f"ref {text}")
            differs = d
        judged = any(x.startswith("ref") for x in parts) or (stem.endswith("_b") and parts)  # _a is opened for both
        verdict = "LOOK" if black or differs or not judged else "same"
        look += verdict == "LOOK"
        print(f"{verdict:4}  {n}  " + ("black  " if black else "") + ("  ".join(parts) or "no comparison"))
    print(f"{look} of {len(names)} frame(s) to open (floor: PNG mean |delta| {floors['.png']}, PFM "
          f"{floors['.pfm']}% of the mean" + (f", region {opts['--region']}" if region else "") + ")")
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main(sys.argv[1:]))
