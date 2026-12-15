#!/usr/bin/env python3
"""frames_metric.py RUN_DIR FRAME METRIC [--dump K] [--root DIR] — ONE number of a scenario run, for a `Порог` step.

play_scenario.py calls it once per `Порог <frame> <metric> <op> <number>` line after the frames are shot and compares
the printed number itself. METRIC is one of:
  mean                        mean brightness of FRAME.png, 0-255 (a black capture is under 2)
  max                         the brightest channel value of FRAME.png, 0-255
  ref:<path>                  mean |delta| (0-255) against a reference frame: a PNG, or a directory holding FRAME.png
  refmax:<path>               max |delta| against the same reference
  flicker:<frame>             mean |delta| between FRAME.png and <frame>.png of the same run (two shots of a still view)
  flickermax:<frame>          max |delta| between the two
  stripes                     mean |dL/dx| / mean |dL/dy| of FRAME.png, L the mean of R, G, B: under 1 the frame
                              varies more down than across; vertical stripes (columns of spikes) lift it over 1
                              (whole water 0.33-0.40, a spiked flow 1.09-4.04, WATER-Z0 D5)
  flickerblock:<first>        mean of flicker over the consecutive pairs of a block, <first> to FRAME (<name>_<i> to
                              <name>_<j>, i < j: the j - i pairs <name>_<k> against <name>_<k-1>); one pair's flicker
                              is not a measure of a resolve, a block of them is
  flickerblockmin:<first>     the smallest flicker over the same pairs: a duplicate shot anywhere in the block (a
                              capture of a frame an earlier shot already saw) reads near 0 and lowers flickerblock
  flickerexcess:<first>,<ref> flickerblock of <first> to FRAME minus flickerblock of the block <ref>_<i> on the same
                              indices: the flicker a resolve adds over a reference of the same trajectory (a burst's
                              path-traced replay, e.g. flickerexcess:pan_1,ptpan on pan_15); under 0 = calmer than it
  shiftcv:<first>             the motion of a layer across the block <first> to FRAME (<name>_<i> to <name>_<j>): the
                              screen shift, pixels, between each two consecutive shots by phase correlation (the
                              block's per-pixel mean removed first, so what stands still - horizon, ground detail -
                              does not vote; low-passed, sub-pixel by an upsampled DFT), then the coefficient of
                              variation of the shift lengths, std / mean. A layer carried at a constant velocity
                              reads near 0; one that waits and then jumps reads toward 1 and over (WIND-NEXT)
  shiftratio:<first>          the largest shift of the same block over the median one: 1 = every step alike
  shiftmean:<first>           the mean shift, pixels per shot: what the two above are measured on. shiftcv and
                              shiftratio refuse a block whose mean shift is under 0.5 px (nothing moves, or the
                              shots are too close: lengthen the step); the ratio's median is floored at the
                              estimator's 1/50 px grid; all three take the region suffix `#x0,y0,x1,y1`
  hdr-ref:<path>              the linear frames (FRAME.pfm, `shot-viewport --hdr`, absolute radiance): mean |a-b| as a
                              percentage of the reference's mean, against a PFM or a directory holding FRAME.pfm
  hdr-flicker:<frame>         the same percentage between FRAME.pfm and <frame>.pfm of the same run (of <frame>'s mean)
  hdr-flickerblock:<first>    the worst such percentage between consecutive PFMs of the run, from <first>.pfm to
                              FRAME.pfm in the order they were shot (the files' write times)
                              every hdr- metric takes a region suffix `#x0,y0,x1,y1` (fractions of the width and
                              height from the top-left), e.g. hdr-flicker:still_0#0.011,0.152,0.129,0.913
  profile:gpu-system:<System> GPU ms of a system (RDG::GpuStat name: Shadows, GlobalIllumination, ...) in that dump's
                              «GPU per system» table; a system with no row is an error, not a zero
  profile:frame-ms            wall ms of a frame in the `profile-dump` taken before FRAME was shot
  profile:gpu-frame-ms        GPU ms of a frame in that dump
  profile:device-local-mb     device-local memory in that dump, MB
  profile:water-spike-ratio   the water surface's worst height outlier over 2 x its amplitude in that dump (GOALS 1,
                              Water/Public/WaterFlowSurfaceMeasure.hpp); <= 1 is whole. A dump that says
                              `Water surface: none (...)` has nothing to measure: refused with its reason, never 0
  profile:wind-gust-bend      the probe blade's largest tip bend since the dump before over its largest bend in the
                              window before that (a gust window over a calm one; WIND-NEXT, the engine's
                              `Wind bend:` line of a profile-dump)
  profile:wind-gust-overshoot the same blade's bend past its steady value under the gust, over that value (0.05-0.5 = a
                              damped spring; 0 = it never swings past; over 1 = it rings)
  profile:wind-direction-drift-deg  the largest angle, degrees, between the wind at the probe and the window's mean
  profile:<column>:<scope>    a cell of that dump's per-pass table: <column> is the header name with dashes for spaces
                              (cpu-ms, gpu-ms, gpu-self, cpu-self, cpu-wait, cpu-max, cpu-p99, x = calls), <scope> the
                              row name as editor.log prints it; the first row of that name; a scope that did not run
                              has no row, and that is an error, not a zero
A relative <path> is taken from --root (default: the current directory). --dump K names the K-th `profile-dump` of
the run's editor.log (1 = the first); play_scenario passes the count of dumps taken before FRAME.
Prints the number alone and exits 0; prints `frames_metric: <reason>` and exits 2 when it cannot be measured.
The image numbers are frames_triage.py's own (`load`, `delta`): one definition of mean/max |delta| for triage and gate.
"""
import os
import re
import sys

DUMP_BEGIN = "[Profiler] ---- per-pass breakdown"
GPU_SYSTEM_TABLE = "GPU per system"  # the header of the per-system table that follows «GPU per pass» in a dump
GPU_SYSTEM_ROW = re.compile(r"^\s*([A-Za-z]+)\s+([0-9.]+)\s*$")
DUMP_TABLES_END = "[Profiler] ---- "  # the next section (GPU per pass) or `---- end ----` closes the first table
MARK = "[Profiler] "
FRAME_LEVEL = {
    "frame-ms": re.compile(r"Frame \(wall\) ([0-9.]+) ms"),
    "gpu-frame-ms": re.compile(r"GPU frame ([0-9.]+) ms"),
    "device-local-mb": re.compile(r"device-local ([0-9.]+) MB"),
    "water-spike-ratio": re.compile(r"Water surface: spike ratio ([0-9.]+)"),
    "wind-gust-bend": re.compile(r"Wind bend: gust over calm ([0-9.]+)"),
    "wind-gust-overshoot": re.compile(r"Wind bend: .*overshoot ([0-9.]+)"),
    "wind-direction-drift-deg": re.compile(r"Wind bend: .*direction drift ([0-9.]+) deg"),
}
# A frame-level line that says the value has nothing to measure, and why: the metric refuses with it.
FRAME_LEVEL_NONE = {
    "water-spike-ratio": re.compile(r"Water surface: none \(.*\)"),
}


class Refused(Exception):
    pass


def image_metric(run, frame, kind, arg, root):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load, delta  # exits 2 with its own reason when numpy/Pillow are missing

    def png(path):
        if not os.path.isfile(path):
            raise Refused(f"{path} does not exist")
        return load(path)

    img = png(os.path.join(run, frame + ".png"))
    if kind == "mean":
        return float(img.mean())
    if kind == "stripes":
        lum = img.mean(axis=2)
        across = float(abs(lum[:, 1:] - lum[:, :-1]).mean())
        down = float(abs(lum[1:, :] - lum[:-1, :]).mean())
        if down == 0.0:
            raise Refused(f"{frame}.png does not vary down its rows (a flat capture): stripes is undefined")
        return across / down
    if kind == "max":
        return float(img.max())
    if not arg:
        raise Refused(f"metric «{kind}» needs an argument: {kind}:<{'path' if kind.startswith('ref') else 'frame'}>")
    if kind.startswith("ref"):
        path = arg if os.path.isabs(arg) else os.path.join(root, arg)
        if os.path.isdir(path):
            path = os.path.join(path, frame + ".png")
    else:
        if arg == frame:
            raise Refused(f"flicker of {frame} against itself is always 0")
        path = os.path.join(run, arg + ".png")
    d = delta(img, png(path))
    if d is None:
        raise Refused(f"{path} has another size than {frame}.png")
    return float(d[1] if kind.endswith("max") else d[0])


def hdr_metric(run, frame, kind, arg, root):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load_pfm, hdr_delta, parse_region

    arg, _, region_text = arg.partition("#")
    if not arg:
        raise Refused(f"metric «{kind}» needs an argument: {kind}:<{'path' if kind == 'hdr-ref' else 'frame'}>")
    try:
        region = parse_region(region_text) if region_text else None
    except ValueError as e:
        raise Refused(str(e))

    def pfm(path):
        if not os.path.isfile(path):
            raise Refused(f"{path} does not exist (a linear frame is shot by `Тогда-вид` under `Мерило`)")
        try:
            return load_pfm(path)
        except ValueError as e:
            raise Refused(str(e))

    def percent(a_path, b_path):
        try:
            d = hdr_delta(pfm(a_path), pfm(b_path), region)
        except ValueError as e:
            raise Refused(f"{b_path}: {e}")
        if d is None:
            raise Refused(f"{a_path} and {b_path} differ in size")
        return d

    mine = os.path.join(run, frame + ".pfm")
    if kind == "hdr-ref":
        path = arg if os.path.isabs(arg) else os.path.join(root, arg)
        if os.path.isdir(path):
            path = os.path.join(path, frame + ".pfm")
        return percent(mine, path)
    if arg == frame:
        raise Refused(f"{kind} of {frame} against itself is always 0")
    if kind == "hdr-flicker":
        return percent(mine, os.path.join(run, arg + ".pfm"))
    shot = sorted((n for n in os.listdir(run) if n.lower().endswith(".pfm")),
                  key=lambda n: os.path.getmtime(os.path.join(run, n)))
    names = [n[:-4] for n in shot]
    if arg not in names or frame not in names:
        raise Refused(f"hdr-flickerblock needs {arg}.pfm and {frame}.pfm in {run}")
    first, last = names.index(arg), names.index(frame)
    if first >= last:
        raise Refused(f"{arg}.pfm was not shot before {frame}.pfm")
    block = names[first:last + 1]
    return max(percent(os.path.join(run, a + ".pfm"), os.path.join(run, b + ".pfm")) for a, b in zip(block, block[1:]))


def gpu_systems(log_path, k=None):
    """{system: GPU ms} of the K-th profile dump's «GPU per system» table in log_path (k None = the last dump)."""
    tables, rows, inside = [], None, False
    with open(log_path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if DUMP_BEGIN in line:
                tables.append({})
                rows, inside = tables[-1], False
                continue
            if rows is None or MARK not in line:
                continue
            text = line.split(MARK, 1)[1].rstrip()
            if GPU_SYSTEM_TABLE in text:
                inside = True
                continue
            if inside:
                m = GPU_SYSTEM_ROW.match(text)
                if m:
                    rows[m.group(1)] = float(m.group(2))
                elif rows:
                    inside = False
    if not tables:
        raise Refused(f"{log_path} holds no profile dump")
    if k is not None and not 1 <= k <= len(tables):
        raise Refused(f"{log_path} holds {len(tables)} profile dump(s), dump {k} was asked")
    table = tables[-1 if k is None else k - 1]
    if not table:
        raise Refused(f"dump {len(tables) if k is None else k} has no «{GPU_SYSTEM_TABLE}» table")
    return table


def dump_lines(run, k):
    """The lines (text after `[Profiler] `) of the K-th profile-dump's header and per-pass table in RUN_DIR/editor.log."""
    path = os.path.join(run, "editor.log")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    if k < 1:
        raise Refused("no `profile-dump` step before this frame (a profile metric reads the dump taken before its frame)")
    seen, out = 0, []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if DUMP_BEGIN in line:
                seen += 1
                if seen > k:
                    break
                continue
            if seen == k:
                if DUMP_TABLES_END in line:
                    break
                if MARK in line:
                    out.append(line.split(MARK, 1)[1].rstrip())
    if seen < k:
        raise Refused(f"editor.log holds {seen} profile dump(s), dump {k} was asked")
    return out


def profile_metric(run, arg, k):
    lines = dump_lines(run, k)
    column, _, scope = arg.partition(":")
    if column == "gpu-system":
        if k < 1:
            raise Refused("no `profile-dump` step before this frame (a profile metric reads the dump taken before it)")
        path = os.path.join(run, "editor.log")
        if not os.path.isfile(path):
            raise Refused(f"{path} does not exist")
        table = gpu_systems(path, k)
        if scope not in table:
            raise Refused(f"system «{scope}» has no row in dump {k} ({', '.join(table)})")
        return table[scope]
    if not scope:
        rx = FRAME_LEVEL.get(column)
        if rx is None:
            raise Refused(f"profile:{column} is not a frame-level value ({', '.join(FRAME_LEVEL)}); a table cell is "
                          "profile:<column>:<scope>")
        none = FRAME_LEVEL_NONE.get(column)
        for line in lines:
            m = rx.search(line)
            if m:
                return float(m.group(1))
            if none is not None and none.search(line):
                raise Refused(f"dump {k}: {none.search(line).group(0)}")
        raise Refused(f"dump {k} has no «{column}» line")
    header = next((i for i, l in enumerate(lines) if l.split()[:1] == ["scope"]), None)
    if header is None:
        raise Refused(f"dump {k} has no per-pass table")
    columns = [c.replace(" ", "-") for c in re.split(r"\s{2,}", lines[header].strip())[1:]]
    if column not in columns:
        raise Refused(f"the per-pass table has no column «{column}» ({', '.join(dict.fromkeys(columns))})")
    want = " ".join(scope.split())
    for line in lines[header + 1:]:
        words = line.split()
        if len(words) > len(columns) and " ".join(words[:-len(columns)]) == want:
            try:
                return float(words[len(words) - len(columns) + columns.index(column)])
            except ValueError:
                raise Refused(f"scope «{want}» column «{column}» is «{line.strip()}», not a number")
    raise Refused(f"scope «{want}» is not in dump {k}: it did not execute, or the name differs from editor.log's")


def block_metric(run, frame, first, root, kind):
    def split(name):
        stem, _, index = name.rpartition("_")
        if not stem or not index.isdigit():
            raise Refused(f"«{name}» is not a block frame <name>_<index>")
        return stem, int(index)

    stem, last = split(frame)
    first_stem, start = split(first)
    if first_stem != stem or start >= last:
        raise Refused(f"{kind} needs <first> before {frame} in the same block, got «{first}»")
    pairs = [image_metric(run, f"{stem}_{i}", "flicker", f"{stem}_{i - 1}", root) for i in range(start + 1, last + 1)]
    return min(pairs) if kind == "flickerblockmin" else sum(pairs) / len(pairs)


SHIFT_MIN_MEAN_PX = 0.5     # under this a block's motion is not measurable: the CV would be the estimator's noise
SHIFT_LOWPASS_PX = 6.0      # wavelengths under ~this many pixels (TAA grain, blades) do not vote on the shift
SHIFT_UPSAMPLE = 50         # sub-pixel grid of the peak refinement: 1/50 px


def shift_series(run, frame, first, region=None):
    """[(dx, dy)] pixels between consecutive shots of the block <first>..FRAME, in shot order (phase correlation)."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load
    import numpy as np

    def split(name):
        stem, _, index = name.rpartition("_")
        if not stem or not index.isdigit():
            raise Refused(f"«{name}» is not a block frame <name>_<index>")
        return stem, int(index)

    stem, last = split(frame)
    first_stem, start = split(first)
    if first_stem != stem or last - start < 3:
        raise Refused(f"a shift block needs <first> at least 3 shots before {frame} in the same block, got «{first}»")
    lums = []
    for i in range(start, last + 1):
        path = os.path.join(run, f"{stem}_{i}.png")
        if not os.path.isfile(path):
            raise Refused(f"{path} does not exist")
        img = np.asarray(load(path), dtype=np.float64)
        lum = img.mean(axis=2) if img.ndim == 3 else img
        if region:
            h, w = lum.shape
            x0, y0, x1, y1 = region
            lum = lum[int(y0 * h):int(y1 * h), int(x0 * w):int(x1 * w)]
        if lums and lum.shape != lums[0].shape:
            raise Refused(f"{path} has another size than the block's first shot")
        lums.append(lum)
    h, w = lums[0].shape
    if h < 32 or w < 32:
        raise Refused(f"the region is {w}x{h} px: too small to correlate")
    still = sum(lums) / len(lums)
    window = np.outer(np.hanning(h), np.hanning(w))
    fy = np.fft.fftfreq(h)[:, None]
    fx = np.fft.fftfreq(w)[None, :]
    lowpass = np.exp(-(fx * fx + fy * fy) * (2.0 * np.pi * SHIFT_LOWPASS_PX / 2.355) ** 2 / 2.0)
    spectra = [np.fft.fft2((lum - still) * window) for lum in lums]
    shifts = []
    for a, b in zip(spectra, spectra[1:]):
        cross = b * np.conj(a)
        cross = cross / np.maximum(np.abs(cross), 1e-12) * lowpass
        corr = np.fft.ifft2(cross).real
        py, px = np.unravel_index(int(np.argmax(corr)), corr.shape)
        # the peak refined on a 1/SHIFT_UPSAMPLE px grid, +-1.5 px around it: the inverse DFT evaluated there directly
        offs = np.arange(-1.5, 1.5 + 1e-9, 1.0 / SHIFT_UPSAMPLE)
        ky = np.exp(2j * np.pi * np.outer(py + offs, np.fft.fftfreq(h)))
        kx = np.exp(2j * np.pi * np.outer(np.fft.fftfreq(w), px + offs))
        fine = (ky @ cross @ kx).real
        iy, ix = np.unravel_index(int(np.argmax(fine)), fine.shape)
        dy, dx = py + offs[iy], px + offs[ix]
        shifts.append((dx - w if dx > w / 2 else dx, dy - h if dy > h / 2 else dy))
    return shifts


def shift_metric(run, frame, kind, arg):
    import numpy as np
    first, _, box = arg.partition("#")
    region = None
    if box:
        try:
            region = [float(v) for v in box.split(",")]
        except ValueError:
            region = []
        if len(region) != 4 or not (0.0 <= region[0] < region[2] <= 1.0 and 0.0 <= region[1] < region[3] <= 1.0):
            raise Refused(f"region «#{box}» is not #x0,y0,x1,y1 in fractions of the frame")
    if not first:
        raise Refused(f"metric «{kind}» needs an argument: {kind}:<first>")
    lengths = np.array([float(np.hypot(dx, dy)) for dx, dy in shift_series(run, frame, first, region)])
    if kind == "shiftmean":
        return float(lengths.mean())
    if lengths.mean() < SHIFT_MIN_MEAN_PX:
        raise Refused(f"the block moves {lengths.mean():.3f} px a shot on average, under {SHIFT_MIN_MEAN_PX}: nothing "
                      "moves there, or the shots are too close to measure")
    if kind == "shiftcv":
        return float(lengths.std() / lengths.mean())
    # a layer that waits between jumps has a median of ~0: the ratio is then counted against the estimator's grid
    return float(lengths.max() / max(float(np.median(lengths)), 1.0 / SHIFT_UPSAMPLE))


def excess_metric(run, frame, arg, root):
    first, _, ref = arg.partition(",")
    if not first or not ref or "," in ref:
        raise Refused("metric «flickerexcess» needs flickerexcess:<first>,<ref stem>")
    stem, _, last = frame.rpartition("_")
    _, _, start = first.rpartition("_")
    if ref == stem:
        raise Refused(f"flickerexcess of block {stem} against itself is always 0")
    mine = block_metric(run, frame, first, root, "flickerblock")
    return mine - block_metric(run, f"{ref}_{last}", f"{ref}_{start}", root, "flickerblock")


def measure(run, frame, metric, k, root):
    kind, _, arg = metric.partition(":")
    if kind == "profile":
        return profile_metric(run, arg, k)
    if kind in ("flickerblock", "flickerblockmin"):
        if not arg:
            raise Refused(f"metric «{kind}» needs an argument: {kind}:<first>")
        return block_metric(run, frame, arg, root, kind)
    if kind == "flickerexcess":
        return excess_metric(run, frame, arg, root)
    if kind in ("shiftcv", "shiftratio", "shiftmean"):
        return shift_metric(run, frame, kind, arg)
    if kind in ("mean", "max", "stripes", "ref", "refmax", "flicker", "flickermax"):
        if kind in ("mean", "max", "stripes") and arg:
            raise Refused(f"metric «{kind}» takes no argument")
        return image_metric(run, frame, kind, arg, root)
    if kind in ("hdr-ref", "hdr-flicker", "hdr-flickerblock"):
        return hdr_metric(run, frame, kind, arg, root)
    raise Refused(f"unknown metric «{kind}» (mean, max, stripes, ref:, refmax:, flicker:, flickermax:, flickerblock:, flickerblockmin:, "
                  "flickerexcess:, shiftcv:, shiftratio:, shiftmean:, hdr-ref:, hdr-flicker:, hdr-flickerblock:, profile:)")


def main(argv):
    opts = {"--dump": "0", "--root": os.getcwd()}
    for name in opts:
        if name in argv:
            i = argv.index(name)
            if i + 1 >= len(argv):
                print(f"frames_metric: {name} needs a value")
                return 2
            opts[name] = argv[i + 1]
            argv = argv[:i] + argv[i + 2:]
    if len(argv) != 3 or not os.path.isdir(argv[0]) or not opts["--dump"].isdigit():
        print(__doc__.strip().splitlines()[0])
        return 2
    try:
        value = measure(argv[0], argv[1], argv[2], int(opts["--dump"]), opts["--root"])
    except Refused as e:
        print(f"frames_metric: {e}")
        return 2
    print(f"{value:.6g}")
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main(sys.argv[1:]))
