#!/usr/bin/env python3
"""frames_metric.py RUN_DIR FRAME METRIC [--dump K] [--root DIR] — ONE number of a scenario run, for a `Порог` step.

play_scenario.py calls it once per `Порог <frame> <metric> <op> <number>` line after the frames are shot and compares
the printed number itself. METRIC is one of:
  mean                        mean brightness of FRAME.png, 0-255 (a black capture is under 2)
  max                         the brightest channel value of FRAME.png, 0-255
  p5                          the 5th percentile of FRAME.png's Rec.709 luma (0.2126 R + 0.7152 G + 0.0722 B of the
                              stored 0-255 values): the dark tail of a view (a sunlit meadow photo reads 33-43)
  luma                        the mean Rec.709 luma (as p5, 0-255) of FRAME.png: a sky band against its reference
  below:<v>                   the percentage of FRAME.png's pixels whose luma (as p5) is under <v>
  sat                         the mean over pixels of (max - min) / max of the R, G, B values, 0 where max is 0
  greenred                    the mean G over the mean R, each mean decoded from sRGB to linear: the hue, over 1 greener
                              p5, luma, below:, sat and greenred take the region suffix `#x0,y0,x1,y1` of the hdr- metrics,
                              e.g. below:50#0,0.45,1,1 or sat#0,0.45,1,1 (the lower 55 % of the frame)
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
  changed:<first>,<step>      the percentage of pixels that change, worst pair of the block: per consecutive pair
                              (<first> to FRAME, as flickerblock), the pixels whose |dR| + |dG| + |dB| (0-255 levels)
                              is over <step>; the largest over the pairs. A still view reads 0 (TAA 0.0000, DLSS
                              0.0003 at step 30); blade edges that jump read it (SMAA 0.3655). A rest cycle of 32
                              frames is seen only by a block of 34 (33 pairs hold one cycle close)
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
  flickermoved:<first>        the change of a block that its travel does not explain, 0-255: per consecutive pair
                              (<first> to FRAME, as flickerblock), each 16 px block of the centre half of the earlier
                              frame's luminance is moved onto the later one by the shift with the least mean |delta|
                              (integer within 6 px, then a continuous shift within 1 px on a 2x band-limited
                              upsample); the mean over blocks and pairs of what is left. A frame that only travelled
                              reads 0.32 (8-bit rounding)
  flickermovedexcess:<first>,<ref>
                              flickermoved of <first> to FRAME minus flickermoved of the block <ref>_<i> on the same
                              indices: the travel-compensated change a series adds over a series of the same path
                              (the pan over its supersampled replay); under 0 = calmer than it. Between two resolves
                              of different sharpness it measures the sharpness: use flickermovedmatched
  flickermovedmatched:<first>,<ref>
                              flickermovedexcess at EQUAL sharpness: the sharper of the two blocks is blurred (one
                              gaussian sigma for all its frames, bisection over 0..3 px, rounded to 8 bits) until its
                              frame two thirds along (10 of 0..15) reads the other's `sharp` (TSR's pan or glide over
                              TAA's on the same path)
  flickermovedlag:<first>,<n> the drift of a turn: moved_pair (as flickermoved) over the pairs n frames apart,
                              <stem>_<i> against <stem>_<i-n> from <first> to FRAME, on the centre third of the
                              columns only (there a yaw turn's travel over n frames is a whole number of pixels to
                              within 5.4 % at FOV 70: n = 9 is 3.97 px at Camera.Spin 0.02); a converged series reads
                              the ruler's floor, a resolve whose picture drifts reads the drift. A block of n frames or
                              fewer is refused
  flickermovedlagexcess:<first>,<n>,<ref>
                              flickermovedlag of <first> to FRAME minus flickermovedlag of the block <ref>_<i> on the
                              same indices times sharp(series) / sharp(ref), both on the same centre-third window of
                              the frame two thirds along (10 of 0..15): the drift a resolve adds over the same poses
                              held until converged at the same render resolution (gt200, gttaa), at its own contrast;
                              a missing reference frame is refused
  flickermovedlagexcessband:<first>,<n>,<ref>,<r0>,<r1>
                              flickermovedlagexcess on one band of the centre-third window: its rows floor(r0 H) ..
                              floor(r1 H), 0 <= r0 < r1 <= 1, both sharp readings (the Laplacian of the whole band,
                              frame two thirds along) on that same band; the trees and fence, the mid field and the
                              near field of a turn read apart (design S:/aftmp/DESIGN-GRASS-TAA-ZERO.md D8). A band of
                              fewer than LAG_BAND_MIN_ROWS rows is refused
  flickermovedrigid:<dx>,<dy> the instrument's own floor on FRAME's spectrum: FRAME's luminance shifted rigidly (a
                              Fourier shift, 64 px mirrored borders) by i (dx, dy) px, i = 0..3, each rounded to 8
                              bits, and flickermoved of those four; a series that only travelled, so a compensation
                              without band loss reads the rounding alone (0.316 at 0.443,0 on TSR 200 % and TAA alike)
  flickerblockat:<first>,<s>  flickerblock of <first> to FRAME blurred the same way until its frame two thirds along
  flickermovedat:<first>,<s>  reads sharp <s>, and flickermoved of it: an absolute ceiling stated at a sharpness, so a
                              sharper resolve is not read as a less stable one; a block softer than <s> is refused
  sharp                       mean |4 L - up - down - left - right| of FRAME.png's luminance (0.299, 0.587, 0.114; 8-bit
                              levels) over the centre half (rows H/4..3H/4, columns W/4..3W/4): the picture's sharpness
  sharp:<frame>               the same Laplacian over the WHOLE of FRAME.png over the same of <frame>.png of the run:
                              a moving series' sharpness against the same method converged on the same pose from a
                              fresh history (SMEAR-WALK: w50tsr_31 against w50tsrtruth_31); 1 = as sharp as the
                              truth. <frame> equal to FRAME (always 1) and a <frame> with no detail (0) are refused
  sharpband:<r0>,<r1>         sharp over rows r0 H..r1 H, columns W/8..7W/8 (crawl.py's far 0.02,0.30, near 0.55,0.95)
  sharpband:<x0>,<y0>,<x1>,<y1>
                              the same over the box x0 W..x1 W, y0 H..y1 H (fractions of the width and height from the
                              top-left; the path of FIELD_Barn's ring_s is 0.70,0.20,0.95,0.95)
  bandstep:<x0>,<y0>,<x1>,<y1>
                              the sharpest step down a column band (fractions of the width and height from the
                              top-left): FRAME.png's Rec.709 luma (as p5, 0-255) averaged over the columns x0 W..x1 W
                              per row; with a band of b = max(2, round(40 H / 1080)) rows, the largest
                              |mean(rows y-b..y-1) - mean(rows y..y+b-1)| over y in [y0 H + b, y1 H - b). A line across
                              the view (a ring on the ground) reads its step; a smooth field reads its natural bands
  hueband:<x0>,<y0>,<x1>,<y1> the hue drift down a box (fractions as bandstep): FRAME.png's stored values over 255 to
                              YIQ (I = 0.596 R - 0.274 G - 0.322 B, Q = 0.211 R - 0.523 G + 0.312 B); the box cut in
                              bands of b rows (b as bandstep) from y0 H; per band with >= 200 pixels of I > 0.02 the
                              mean atan2(Q, I); the result max - min over those bands, in radians. A path of one brown
                              from the feet to the far end reads ~0; a hue rotated by distance or patch reads its range
  halo:<frame>                mean over FRAME.png of max(L - max3x3(Lref), 0) + max(min3x3(Lref) - L, 0), Lref the
                              luminance of <frame> of the same run: the ringing (bright and dark rims) a resolve adds
                              outside the local range of a reference view
  sparkle:<stem>[_<first>]    one-frame flashes of a burst, <stem>_<first> (default 0) to FRAME: per frame, the
                              pixels brighter than BOTH motion-compensated neighbour frames by > 0.15 (luminance 0-1 at 448x168, so a
                              count does not depend on the capture size); the median over the frames. A still or a
                              steady motion reads ~0; blade edges that flash on every frame of a fly read hundreds
                              (16 px block matching, so a blade that only travelled is not counted); clip_check.py's size and step.
                              Its floor is the frame's crispness, not flicker: a burst of converged poses, which cannot
                              flicker, reads what DLSS in motion reads (vref 66.5, vdlss 67.5, GRASS-SPARKLE), so an
                              absolute count means nothing - compare it only as sparkleexcess within one burst
  sparkleexcess:<stem>[_<first>],<ref>
                              sparkle of <stem> minus sparkle of the burst <ref>_<i> on the same indices: the
                              flashes a resolve adds over a reference of the same trajectory (the 200 % replay);
                              the count's own floor - the crispness and the block matching's misses - is in both and
                              cancels; at or under 0 = no more flashes than the reference
  posepop:<stem>,<ref>        one-frame flashes against the SAME pose converged: per index k = 0..FRAME's, the pixels
                              of <stem>_k brighter than <ref>_k by > 0.15 (luminance 0-1 at 448x168, as sparkle:);
                              the median over the frames. No motion estimate - pose k of both bursts is one camera and
                              one world step (`frames --hold` converges the reference's poses); refused when the
                              bursts differ in length or a frame is missing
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
  profile:device-local-mb     device-local memory in that dump, MB (the driver's usage: saturates at the budget)
  profile:vma-mb              the high-water of the bytes VMA's live allocations hold in every heap over the counted
                              frames of the last `frames N` before that dump (its memory window), MB
  profile:blocks-mb           the high-water of VMA's block bytes over the same window, MB
  profile:owed-mb             the high-water of the bytes queued for deferred destruction over the same window, MB
  profile:mem-<owner>-mb      that window's split by owner (MemoryWindow.hpp kMemoryOwnerKeys: grass, rdg-heaps,
                              ray-tracing, gi, shadows, landscape, meshes, textures, view-targets, other), MB
  profile:host-<kind>-mb      the process's host memory by kind at that dump (ProcessMemory.hpp kHostRegionKeys:
                              private, mapped, image, heap-committed, new-live), MB; `unknown (...)` is refused
  profile:process-peak-mb     the editor's resident-set high-water mark since start in that dump, MB (paged-out
                              private memory is not in it: a private-memory gate is peak-mb)
  profile:host-mb             operator new's live bytes, every host census tag, in that dump, MB
                              (the three: the dump's `memory:` line; `unknown (...)` there is refused with its reason)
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
  peak-mb                     the run's peak editor memory, MB: the largest N of the run's editor.log lines
                              `[run_capped] ... peak=N MB` (one per editor: a mid-run `Проект` starts a second);
                              a log without one is an error, not a zero
  log-count:<text>            the number of the run's editor.log lines holding <text> (0 when none does)
  migrate:<field>:<n>         <field> of the n-th (1 = the first) `[AssetMigrate]` line of the run's editor.log, the
                              line every migrate entry prints (Common/Content/AssetMigrate.hpp FormatMigrationReportLine):
                              closure, written, identical, rewritten, missing, guid-mismatch, bytes, refused (a field the
                              line does not carry - refused on a plan that was not refused - is an error, not a zero);
                              fewer than n such lines is an error
  boot:<key>                  a number of FRAME.boot.txt, the Runtime boot report DesertCtl `runtime-boot` has the
                              Runtime write (key=value lines); <key> one of kBootReportKeys in
                              Desert/Desert/Source/Engine/Core/BootReport.hpp (first-paint-ms, longest-gap-ms, ...);
                              no file, no such line or a value that is not a number is an error, not a zero
  pawn:<key>                  <key> of the last `[PawnProbe] FRAME key=value ...` line of the run's editor.log, the
                              line the scenario's `PawnProbe.report('FRAME')` prints (Engine/Gameplay/PawnControl.hpp
                              PawnProbe::Report: spawndrop, speed, apex, armpop, lookexcess, blocked, inside, ...);
                              no such line, no such key or a value that is not a finite number is an error, not a zero
  fly:<value>:<segment>       a fly measure of the run's `[FrameLog]` segment, lwc:<value> the `[LWC]` probe's mm:
                              scripts/Dev/fly_metrics.py reads them (its docstring lists the values); FRAME only
                              names the step the threshold belongs to
  settle:after-cut            the uncounted frames a measured editor rendered before it settled after the run's last
                              camera cut: the SUM of N over the editor.log lines `[Control] measure: settled after N
                              uncounted frame(s)` after the last `temporal history reset over` line (a settle that
                              flickers settled / not settled is one wait, never its longest stretch); 0 when no
                              `[Control] measure: the editor is not settled` follows that cut (it never waited). Refused
                              without a cut, and when a «not settled» after it has no «settled after» (it never settled)
A relative <path> is taken from --root (default: the current directory). --dump K names the K-th `profile-dump` of
the run's editor.log (1 = the first); play_scenario passes the count of dumps taken before FRAME.
Prints the number alone and exits 0; prints `frames_metric: <reason>` and exits 2 when it cannot be measured.
The image numbers are frames_triage.py's own (`load`, `delta`): one definition of mean/max |delta| for triage and gate.
"""
import math
import os
import re
import sys
from fractions import Fraction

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
    "vma-mb": re.compile(r"memory: vma ([0-9.]+) MB"),
    "process-peak-mb": re.compile(r"process peak ([0-9.]+) MB"),
    "host-mb": re.compile(r"host tagged ([0-9.]+) MB"),
}
# A frame-level line that says the value has nothing to measure, and why: the metric refuses with it.
# MEM-BUDGET2: the memory window's lines (ProfilerWindow.cpp LogMemoryTotals). The owner and host keys are the
# engine's own lists (MemoryWindow.hpp kMemoryOwnerKeys, ProcessMemory.hpp kHostRegionKeys), in their order.
MEMORY_OWNER_KEYS = ("grass", "rdg-heaps", "ray-tracing", "gi", "shadows", "landscape", "meshes", "textures",
                     "view-targets", "other")
HOST_REGION_KEYS = ("private", "mapped", "image", "heap-committed", "new-live")
FRAME_LEVEL["blocks-mb"] = re.compile(r"memory: vma [0-9.]+ MB \(blocks ([0-9.]+) MB\)")
FRAME_LEVEL["owed-mb"] = re.compile(r"memory: vma [0-9.]+ MB .*, owed ([0-9.]+) MB")
for _key in MEMORY_OWNER_KEYS:
    FRAME_LEVEL[f"mem-{_key}-mb"] = re.compile(rf"memory window: {re.escape(_key)} ([0-9.]+) MB")
for _key in HOST_REGION_KEYS:
    FRAME_LEVEL[f"host-{_key}-mb"] = re.compile(rf"memory host: {re.escape(_key)} ([0-9.]+) MB")
FRAME_LEVEL_NONE = {
    "water-spike-ratio": re.compile(r"Water surface: none \(.*\)"),
    "vma-mb": re.compile(r"vma unknown \([^)]*\)"),
    "process-peak-mb": re.compile(r"process peak unknown \([^)]*\)"),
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


TONE_METRICS = ("p5", "luma", "below", "sat", "greenred")
REC709 = (0.2126, 0.7152, 0.0722)


def tone_metric(run, frame, kind, rest):
    """A tone number of FRAME.png over an optional region; `rest` is what follows the name: `[:<arg>][#region]`."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load, np, parse_region, crop

    head, _, region_text = rest.partition("#")
    if head and not head.startswith(":"):
        raise Refused(f"metric «{kind}{rest}» is not {kind}[:<arg>][#x0,y0,x1,y1]")
    arg = head[1:]
    if kind == "below":
        try:
            level = float(arg)
        except ValueError:
            raise Refused("metric «below» needs a luma level: below:<v>[#x0,y0,x1,y1]")
    elif arg:
        raise Refused(f"metric «{kind}» takes no argument, only a region: {kind}[#x0,y0,x1,y1]")
    try:
        region = parse_region(region_text) if region_text else None
    except ValueError as e:
        raise Refused(str(e))
    path = os.path.join(run, frame + ".png")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    rgb = crop(load(path), region).astype(np.float64)
    if kind in ("p5", "luma", "below"):
        luma = rgb @ np.array(REC709)
        if kind == "p5":
            return float(np.percentile(luma, 5.0))
        if kind == "luma":  # mean Rec.709 luma of the region (a sky band against its reference)
            return float(luma.mean())
        return float((luma < level).mean() * 100.0)
    if kind == "sat":
        hi = rgb.max(axis=2)
        lo = rgb.min(axis=2)
        return float(np.where(hi > 0.0, (hi - lo) / np.maximum(hi, 1.0), 0.0).mean())
    def linear(mean):  # the sRGB transfer decoded, of a channel's mean over the region
        c = mean / 255.0
        return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4

    red = linear(float(rgb[..., 0].mean()))
    if red == 0.0:
        raise Refused(f"{frame}.png has no red in the region: greenred is undefined")
    return linear(float(rgb[..., 1].mean())) / red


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


SPARKLE_SIZE = (448, 168)  # the size the sparkle and posepop counts are taken at (clip_check.py's)
SPARKLE_STEP = 0.15        # brighter than both neighbours (sparkle) / than the converged pose (posepop) by more than
                           # this (luminance 0-1)
# The floor of `sparkle:` is the frame's crispness, not flicker: a burst of converged poses (`--hold 32`, nothing to
# flicker) reads 66.5 where DLSS in motion reads 67.5 (GRASS-SPARKLE, scn-1208-171300) - block matching cannot hold
# sharp grass to the pixel. An absolute sparkle count is never a gate; it is compared only as `sparkleexcess` inside
# one burst. Flashes against the truth are `posepop:` (the same pose converged, no motion estimate).


SPARKLE_BLOCK = 16          # motion compensation: one integer shift per block of this many pixels
SPARKLE_REACH = 10          # ...searched up to this many pixels each way (a fly's lower rows move 2-9 px/frame)


def sparkle_compensated(cur, other):
    """`other` moved onto `cur`: per SPARKLE_BLOCK block the integer shift within SPARKLE_REACH with the least
    absolute difference (block matching, as a codec's motion search). A blade that only moved is then where it was,
    so what stays brighter than both compensated neighbours flashed, it did not travel (GRASS-SPARKLE try 2: a rigid
    shift of one still frame by 4 px/frame counts 677-765 uncompensated, a real fly 340 -> 5 compensated)."""
    import numpy as np
    h0, w0 = cur.shape
    bs, r = SPARKLE_BLOCK, SPARKLE_REACH
    # Every pixel belongs to a block: the rows and columns past the last whole block (168 % 16 = 8 rows) were never
    # compensated and counted every travelling blade as a flash (GRASS-ROOT-FIX1: 251 of fpan's 280).
    hb, wb = -(-h0 // bs), -(-w0 // bs)
    h, w = hb * bs, wb * bs
    cur = np.pad(cur, ((0, h - h0), (0, w - w0)), mode="edge")
    other = np.pad(other, ((0, h - h0), (0, w - w0)), mode="edge")
    padded = np.pad(other, r, mode="edge")
    best = np.full((hb, wb), np.inf, dtype=np.float32)
    out = other.copy()
    for dy in range(-r, r + 1):
        for dx in range(-r, r + 1):
            moved = padded[r + dy:r + dy + h, r + dx:r + dx + w]
            sad = np.abs(moved - cur)[:hb * bs, :wb * bs].reshape(hb, bs, wb, bs).sum((1, 3))
            better = sad < best
            if not better.any():
                continue
            best = np.where(better, sad, best)
            mask = np.repeat(np.repeat(better, bs, 0), bs, 1)
            region = out[:hb * bs, :wb * bs]
            region[mask] = moved[:hb * bs, :wb * bs][mask]
    return out[:h0, :w0]


def sparkle_counts(frames):
    """Per inner frame of a burst (a sequence of HxW luminance arrays 0-1): the pixels brighter than both
    motion-compensated neighbours by more than SPARKLE_STEP (the `sparkle:` gate)."""
    import numpy as np
    counts = []
    for i in range(1, len(frames) - 1):
        cur = frames[i]
        prev = sparkle_compensated(cur, frames[i - 1])
        nxt = sparkle_compensated(cur, frames[i + 1])
        counts.append(int(((cur - np.maximum(prev, nxt)) > SPARKLE_STEP).sum()))
    return np.array(counts)


def sparkle_metric(run, frame, arg):
    import numpy as np
    from PIL import Image
    stem, _, last = frame.rpartition("_")
    if not stem or not last.isdigit():
        raise Refused(f"«{frame}» is not a burst frame <stem>_<index>")
    want, first = arg, "0"
    head, _, tail = arg.rpartition("_")
    if head and tail.isdigit():
        want, first = head, tail
    if want != stem:
        raise Refused(f"sparkle:{arg} names another burst than {frame}")
    start, end = int(first), int(last)
    if end - start < 2:
        raise Refused(f"sparkle needs at least 3 frames of {stem}, got {start}..{end}")
    frames = []
    for i in range(start, end + 1):
        path = os.path.join(run, f"{stem}_{i}.png")
        if not os.path.isfile(path):
            raise Refused(f"{path} does not exist: the burst is not whole")
        frames.append(np.asarray(Image.open(path).convert("L").resize(SPARKLE_SIZE), dtype=np.float32) / 255)
    return float(np.median(sparkle_counts(frames)))


def sparkle_excess_metric(run, frame, arg):
    mine, _, ref = arg.partition(",")
    if not mine or not ref or "," in ref or ref.rpartition("_")[2].isdigit():
        raise Refused("metric «sparkleexcess» needs sparkleexcess:<stem>[_<first>],<ref stem> (the reference takes "
                      "the indices of <stem>, it names none)")
    stem, _, last = frame.rpartition("_")
    head, _, tail = mine.rpartition("_")
    first = tail if head and tail.isdigit() else "0"
    if ref == stem:
        raise Refused(f"sparkleexcess of burst {stem} against itself is always 0")
    return sparkle_metric(run, frame, mine) - sparkle_metric(run, f"{ref}_{last}", f"{ref}_{first}")


def burst_length(run, stem):
    """How many frames <stem>_0, <stem>_1, ... the run holds without a gap."""
    n = 0
    while os.path.isfile(os.path.join(run, f"{stem}_{n}.png")):
        n += 1
    return n


def posepop_metric(run, frame, arg):
    """`posepop:<stem>,<ref>`: per pose k = 0..FRAME's index, the pixels of <stem>_k brighter than <ref>_k by more
    than SPARKLE_STEP; the median over the poses. <ref> is the same burst with every pose converged (`frames --hold`),
    so pose k of both is one camera and one world step and no motion estimate stands between them (GRASS-SPARKLE D3:
    block matching reads 96 on one exactly shifted frame)."""
    import numpy as np
    from PIL import Image
    stem, _, ref = arg.partition(",")
    if not stem or not ref or "," in ref or stem.rpartition("_")[2].isdigit() or ref.rpartition("_")[2].isdigit():
        raise Refused("metric «posepop» needs posepop:<stem>,<ref stem> (both bursts from index 0, no index named)")
    if ref == stem:
        raise Refused(f"posepop of burst {stem} against itself is always 0")
    have, _, last = frame.rpartition("_")
    if not have or not last.isdigit():
        raise Refused(f"«{frame}» is not a burst frame <stem>_<index>")
    if have != stem:
        raise Refused(f"posepop:{arg} names another burst than {frame}")
    mine_n, ref_n = burst_length(run, stem), burst_length(run, ref)
    if mine_n != ref_n:
        raise Refused(f"posepop: burst {stem} has {mine_n} frames and {ref} has {ref_n} - the poses do not pair")
    if int(last) >= mine_n:
        raise Refused(f"{os.path.join(run, frame + '.png')} does not exist: the burst is not whole")

    def luminance(name):
        path = os.path.join(run, f"{name}.png")
        return np.asarray(Image.open(path).convert("L").resize(SPARKLE_SIZE), dtype=np.float32) / 255

    counts = [int(((luminance(f"{stem}_{k}") - luminance(f"{ref}_{k}")) > SPARKLE_STEP).sum())
              for k in range(int(last) + 1)]
    return float(np.median(counts))


def block_indexes(frame, first, kind):
    """(stem, start, last) of a block <stem>_<start> .. FRAME = <stem>_<last>, start < last; else Refused."""
    def split(name):
        stem, _, index = name.rpartition("_")
        if not stem or not index.isdigit():
            raise Refused(f"«{name}» is not a block frame <name>_<index>")
        return stem, int(index)

    stem, last = split(frame)
    first_stem, start = split(first)
    if first_stem != stem or start >= last:
        raise Refused(f"{kind} needs <first> before {frame} in the same block, got «{first}»")
    return stem, start, last


def load_series(run, stem, start, last):
    """The frames <stem>_<start> .. <stem>_<last> of the run as int16 RGB arrays (frames_triage.load), all one size."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load  # exits 2 with its own reason when numpy/Pillow are missing
    frames = []
    for i in range(start, last + 1):
        path = os.path.join(run, f"{stem}_{i}.png")
        if not os.path.isfile(path):
            raise Refused(f"{path} does not exist: the block is not whole")
        frames.append(load(path))
        if frames[-1].shape != frames[0].shape:
            raise Refused(f"{path} has another size than {stem}_{start}.png")
    return frames


def block_flicker(frames, kind):
    """flickerblock (mean) or flickerblockmin (least) of mean |delta| (frames_triage.delta) over consecutive pairs."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import delta
    pairs = [delta(frames[i], frames[i - 1])[0] for i in range(1, len(frames))]
    return min(pairs) if kind == "flickerblockmin" else sum(pairs) / len(pairs)


def block_metric(run, frame, first, kind):
    stem, start, last = block_indexes(frame, first, kind)
    return block_flicker(load_series(run, stem, start, last), kind)


SHIFT_MIN_MEAN_PX = 0.5     # under this a block's motion is not measurable: the CV would be the estimator's noise
SHIFT_LOWPASS_PX = 6.0      # wavelengths under ~this many pixels (TAA grain, blades) do not vote on the shift
SHIFT_UPSAMPLE = 50         # sub-pixel grid of the peak refinement: 1/50 px


def shift_series(run, frame, first, kind, region=None):
    """[(dx, dy)] pixels between consecutive shots of the block <first>..FRAME, in shot order (phase correlation)."""
    import numpy as np
    stem, start, last = block_indexes(frame, first, kind)
    if last - start < 3:
        raise Refused(f"a shift block needs <first> at least 3 shots before {frame} in the same block, got «{first}»")
    lums = []
    for img in load_series(run, stem, start, last):
        img = np.asarray(img, dtype=np.float64)
        lum = img.mean(axis=2) if img.ndim == 3 else img
        if region:
            h, w = lum.shape
            x0, y0, x1, y1 = region
            lum = lum[int(y0 * h):int(y1 * h), int(x0 * w):int(x1 * w)]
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
    """shiftcv / shiftratio / shiftmean:<first>[#x0,y0,x1,y1] of the block <first>..FRAME (shift_series)."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import np, parse_region
    first, _, box = arg.partition("#")
    if not first:
        raise Refused(f"metric «{kind}» needs an argument: {kind}:<first>")
    region = None
    if box:
        try:
            region = parse_region(box)
        except ValueError as e:
            raise Refused(str(e))
    lengths = np.array([float(np.hypot(dx, dy)) for dx, dy in shift_series(run, frame, first, kind, region)])
    if kind == "shiftmean":
        return float(lengths.mean())
    if lengths.mean() < SHIFT_MIN_MEAN_PX:
        raise Refused(f"the block moves {lengths.mean():.3f} px a shot on average, under {SHIFT_MIN_MEAN_PX}: nothing "
                      "moves there, or the shots are too close to measure")
    if kind == "shiftcv":
        return float(lengths.std() / lengths.mean())
    # a layer that waits between jumps has a median of ~0: the ratio is then counted against the estimator's grid
    return float(lengths.max() / max(float(np.median(lengths)), 1.0 / SHIFT_UPSAMPLE))


def changed_metric(run, frame, arg):
    """changed:<first>,<step>: per consecutive pair of the block <first> .. FRAME, the percentage of pixels whose
    |dR| + |dG| + |dB| exceeds <step>; the WORST pair (a hold that steps once per cycle is one pair of the block)."""
    first, _, step_text = arg.partition(",")
    try:
        step = float(step_text)
    except ValueError:
        raise Refused(f"metric «changed:{arg}» needs changed:<first>,<step> (<step> a sum of RGB levels, 0-765)")
    if not first or not 0.0 <= step < 765.0:
        raise Refused(f"metric «changed:{arg}» needs changed:<first>,<step> with 0 <= <step> < 765")
    stem, start, last = block_indexes(frame, first, "changed")
    frames = load_series(run, stem, start, last)
    return max(float((abs(frames[i] - frames[i - 1]).sum(axis=2) > step).mean()) * 100.0
               for i in range(1, len(frames)))


def excess_metric(run, frame, arg, kind, block):
    """block(FRAME, <first>) minus block(<ref>_<last>, <ref>_<first>): the same block number of a reference series on
    the same indexes subtracted (flickerexcess over flickerblock, flickermovedexcess over flickermoved)."""
    first, _, ref = arg.partition(",")
    if not first or not ref or "," in ref:
        raise Refused(f"metric «{kind}» needs {kind}:<first>,<ref stem>")
    stem, _, last = frame.rpartition("_")
    _, _, start = first.rpartition("_")
    if ref == stem:
        raise Refused(f"{kind} of block {stem} against itself is always 0")
    return block(frame, first) - block(f"{ref}_{last}", f"{ref}_{start}")


# flickermoved: the change of a burst after its travel is removed, as a codec's motion search splits it (design
# S:/aftmp/DESIGN-GRASS-FLICKER-CLOSE.md). The travel is compensated without losing band (design
# S:/aftmp/DESIGN-GRASS-IDEAL-ROOT-2.md D1, prototype S:/aftmp/GRASS-IDEAL-ROOT-2/moved_pair_proto.py): the earlier
# frame is upsampled 2x by zero-padding its spectrum (exact for a signal band-limited to Nyquist; Shannon), and each
# block is resampled at a continuous shift by a Lanczos kernel on that doubled grid, whose content lies under half its
# Nyquist where the kernel is flat (Turkowski, Graphics Gems I, 1990; a codec's 6/8-tap sub-pixel search). A frame
# shifted rigidly by 0.443 px reads 0.316 (two independent 8-bit roundings, theory 1/3) on any spectrum: TSR 200 %
# and TAA frames read 0.3160 and 0.3159 here, 2.93 and 2.07 under the former bicubic 4x compensation.
MOVED_BLOCK = 16       # px: one shift per block of this size; the measured window is the centre half snapped to it
MOVED_REACH = 6        # px: the integer search reaches this far each way (the pan travels 0.41 px/frame)
MOVED_UPSAMPLE = 2     # the refinement's spectral upsample: sample UPSAMPLE * i of the result lies on pixel i
MOVED_KERNEL = 8       # the Lanczos half-width in texels of the upsampled grid
MOVED_LEVELS = 7       # pattern-search levels of the fractional shift: steps 1/2 .. 1/128 px
MOVED_PAD = 32         # px of mirrored border about the frame before its FFT upsample
MOVED_RIGID_FRAMES = 4         # frames of flickermovedrigid's rigidly shifted series (three pairs)
MOVED_RIGID_PAD = 64           # px of mirrored border about the frame before flickermovedrigid's Fourier shift
MOVED_MARGIN = MOVED_REACH + 1 + MOVED_KERNEL // MOVED_UPSAMPLE  # px about the window: integer + fractional reach + taps
LAG_COLUMNS = (Fraction(1, 3), Fraction(2, 3))  # the lag kinds' window: the centre third of the columns (comment below)
LAG_BAND_MIN_ROWS = 4 * MOVED_BLOCK  # rows: flickermovedlagexcessband's smallest band, moved_window's own floor (its
# centre half starts at (H / 4) snapped down to MOVED_BLOCK, which must be >= MOVED_MARGIN > 0: H / 4 >= MOVED_BLOCK)


def moved_window(img, name):
    """The centre half of frame `name` (a Pillow "L" image) snapped to MOVED_BLOCK: (x0, y0, width, height) in px;
    a frame whose centre half holds no block, or has less than MOVED_MARGIN px about it, is Refused."""
    w, h = img.size
    x0, y0 = (w // 4) // MOVED_BLOCK * MOVED_BLOCK, (h // 4) // MOVED_BLOCK * MOVED_BLOCK
    ww, hh = (w // 2) // MOVED_BLOCK * MOVED_BLOCK, (h // 2) // MOVED_BLOCK * MOVED_BLOCK
    if ww == 0 or hh == 0:
        raise Refused(f"{name} is {w}x{h}: its centre half holds no {MOVED_BLOCK} px block")
    m = MOVED_MARGIN
    if x0 < m or y0 < m:
        raise Refused(f"{name} is {w}x{h}: the motion search would reach {m} px past its centre half, outside the frame")
    return x0, y0, ww, hh


def band_limited_upsample(lum):
    """MOVED_UPSAMPLE x upsample of a luminance array by zero-padding its spectrum (MOVED_PAD px mirrored borders):
    exact interpolation of a signal band-limited to Nyquist; sample MOVED_UPSAMPLE * i of the result lies on pixel i.
    At an even size the Nyquist row and column are halved and mirrored, so the result stays real and symmetric."""
    import numpy as np
    up, pad = MOVED_UPSAMPLE, MOVED_PAD
    p = np.pad(lum.astype(np.float64), pad, mode="reflect")
    h, w = p.shape
    spectrum = np.fft.fftshift(np.fft.fft2(p))
    grid = np.zeros((h * up, w * up), dtype=np.complex128)
    y0, x0 = (h * up) // 2 - h // 2, (w * up) // 2 - w // 2
    grid[y0:y0 + h, x0:x0 + w] = spectrum
    if h % 2 == 0:
        grid[y0, :] *= 0.5
        grid[y0 + h, x0:x0 + w] = grid[y0, x0:x0 + w]
    if w % 2 == 0:
        grid[:, x0] *= 0.5
        grid[:, x0 + w] = grid[:, x0]
    big = np.fft.ifft2(np.fft.ifftshift(grid)).real * (up * up)
    return big[pad * up:(h - pad) * up, pad * up:(w - pad) * up].astype(np.float32)


def moved_pair(cur_luma, prev_luma, cur_name, prev_name):
    """The mean over MOVED_BLOCK blocks of the least mean |difference| left when each block of the earlier frame is
    moved onto the later one (both Pillow "L" images): the integer shift within MOVED_REACH px by the least mean
    |difference|, then a continuous shift within 1 px about it by a pattern search (MOVED_LEVELS levels) that resamples
    the block by a separable Lanczos-MOVED_KERNEL on the earlier frame's band-limited MOVED_UPSAMPLE x upsample,
    clamped to 0..255."""
    import numpy as np
    x0, y0, ww, hh = moved_window(cur_luma, cur_name)
    moved_window(prev_luma, prev_name)
    if cur_luma.size != prev_luma.size:
        raise Refused(f"{prev_name} is {prev_luma.width}x{prev_luma.height}, {cur_name} is "
                      f"{cur_luma.width}x{cur_luma.height}")
    bs, up, kernel = MOVED_BLOCK, MOVED_UPSAMPLE, MOVED_KERNEL
    cur = np.asarray(cur_luma, dtype=np.float32)[y0:y0 + hh, x0:x0 + ww]
    prev = np.asarray(prev_luma, dtype=np.float32)
    hb, wb = hh // bs, ww // bs
    best = np.full((hb, wb), np.inf, dtype=np.float32)
    by = np.zeros((hb, wb), dtype=np.int32)
    bx = np.zeros((hb, wb), dtype=np.int32)
    for dy in range(-MOVED_REACH, MOVED_REACH + 1):
        for dx in range(-MOVED_REACH, MOVED_REACH + 1):
            sad = np.abs(prev[y0 + dy:y0 + dy + hh, x0 + dx:x0 + dx + ww] - cur).reshape(hb, bs, wb, bs).mean((1, 3))
            better = sad < best
            best = np.where(better, sad, best)
            by[better] = dy
            bx[better] = dx
    # Each block's texels on the doubled grid, about its integer shift: up + kernel texels each side hold a shift
    # within 1 px plus the kernel. Sample up * i of the doubled grid lies on source pixel i.
    big = band_limited_upsample(prev)
    nb = hb * wb
    jj, ii = np.divmod(np.arange(nb), wb)
    oy = (y0 + jj * bs + by.ravel()) * up
    ox = (x0 + ii * bs + bx.ravel()) * up
    keep = up + kernel
    size = bs * up + 2 * keep
    ry = oy[:, None] - keep + np.arange(size)[None, :]
    rx = ox[:, None] - keep + np.arange(size)[None, :]
    patch = big[ry[:, :, None], rx[:, None, :]]
    blocks = cur.reshape(hb, bs, wb, bs).transpose(0, 2, 1, 3).reshape(nb, bs, bs)
    taps = 2 * kernel + 1 + 2 * up                       # holds the kernel for any shift within 1 px
    rows = np.arange(bs)[:, None]
    cols = rows * up + np.arange(taps)[None, :]
    offsets = (np.arange(taps) - taps // 2)[None, :]     # doubled-grid texels about the unshifted sample

    def weights(frac):
        """Per block, the (bs, size) matrix that resamples its patch at the fractional shift `frac` px: separable
        Lanczos sinc(k) sinc(k / kernel), |k| < kernel, normalised to sum 1."""
        k = offsets - frac[:, None] * up
        wt = np.sinc(k) * np.sinc(k / kernel) * (np.abs(k) < kernel)
        wt /= wt.sum(1, keepdims=True)
        mat = np.zeros((nb, bs, size), dtype=np.float32)
        mat[:, rows, cols] = wt[:, None, :]
        return mat

    def residual(fy, fx):
        moved = np.clip(weights(fy) @ patch @ weights(fx).transpose(0, 2, 1), 0.0, 255.0)
        return np.abs(moved - blocks).mean((1, 2)).astype(np.float64)

    # Pattern search from the integer shift: the 8 neighbours at steps 1/2 .. 1/2^MOVED_LEVELS px, within 1 px.
    fy = np.zeros(nb)
    fx = np.zeros(nb)
    least = residual(fy, fx)
    step = 0.5
    for _ in range(MOVED_LEVELS):
        cy, cx = fy.copy(), fx.copy()
        for sy in (-1, 0, 1):
            for sx in (-1, 0, 1):
                if sy == 0 and sx == 0:
                    continue
                ty = np.clip(cy + sy * step, -1.0, 1.0)
                tx = np.clip(cx + sx * step, -1.0, 1.0)
                v = residual(ty, tx)
                better = v < least
                least = np.where(better, v, least)
                fy = np.where(better, ty, fy)
                fx = np.where(better, tx, fx)
        step *= 0.5
    return float(least.mean())


def luma(rgb):
    """The Pillow "L" image of an RGB frame array (ITU-R 601: 0.299, 0.587, 0.114, rounded to 8 bits): the luminance
    every motion and sharpness number reads, the same as opening the PNG as "L"."""
    import numpy as np
    from PIL import Image
    return Image.fromarray(np.asarray(rgb, dtype=np.uint8), "RGB").convert("L")


def column_window(frames, columns):
    """RGB frame arrays cut to the columns floor(c0 W) .. floor(c1 W) of their width W, columns = (c0, c1) as
    Fractions (exact: LAG_COLUMNS of a 1787 px frame are 595 .. 1191); None keeps the whole frames."""
    if columns is None:
        return frames
    w = frames[0].shape[1]
    c0, c1 = (math.floor(c * w) for c in columns)
    return [f[:, c0:c1] for f in frames]


def moved_series(frames, names, lag=1, columns=None):
    """The mean of moved_pair over the pairs of a block (RGB frame arrays) `lag` frames apart, frame i against frame
    i - lag, on column_window(frames, columns): flickermoved is lag 1 on the whole frames, flickermovedlag lag n on
    LAG_COLUMNS."""
    if not 1 <= lag < len(frames):
        raise Refused(f"the block {names[0]} .. {names[-1]} ({len(frames)} frames) holds no pair {lag} frames apart")
    lumas = [luma(f) for f in column_window(frames, columns)]
    pairs = [moved_pair(lumas[i], lumas[i - lag], names[i], names[i - lag]) for i in range(lag, len(frames))]
    return sum(pairs) / len(pairs)


def moved_metric(run, frame, first):
    """flickermoved: the mean of moved_pair over the consecutive pairs <stem>_<first + 1> .. FRAME."""
    stem, start, last = block_indexes(frame, first, "flickermoved")
    return moved_series(load_series(run, stem, start, last), [f"{stem}_{i}.png" for i in range(start, last + 1)])


def moved_excess_metric(run, frame, arg):
    """flickermovedexcess: flickermoved of <first> to FRAME minus flickermoved of <ref stem> on the same indexes."""
    return excess_metric(run, frame, arg, "flickermovedexcess", lambda f, s: moved_metric(run, f, s))


def rigid_series(rgb, dx, dy):
    """MOVED_RIGID_FRAMES Pillow "L" images of an RGB frame array's luminance shifted rigidly by i (dx, dy) px, i = 0,
    1, ...: a Fourier shift (MOVED_RIGID_PAD px mirrored borders), each frame rounded to 8 bits and clamped to 0..255.
    A series that only travelled, by construction."""
    import numpy as np
    from PIL import Image
    pad = MOVED_RIGID_PAD
    p = np.pad(np.asarray(luma(rgb), dtype=np.float64), pad, mode="reflect")
    h, w = p.shape
    spectrum = np.fft.fft2(p)
    kx = np.fft.fftfreq(w)[None, :]
    ky = np.fft.fftfreq(h)[:, None]
    frames = []
    for i in range(MOVED_RIGID_FRAMES):
        shifted = np.fft.ifft2(spectrum * np.exp(-2j * np.pi * (kx * i * dx + ky * i * dy))).real[pad:-pad, pad:-pad]
        frames.append(Image.fromarray(np.clip(np.rint(shifted), 0, 255).astype(np.uint8), "L"))
    return frames


def rigid_metric(run, frame, arg):
    """flickermovedrigid:<dx>,<dy>: the instrument's own floor on FRAME's spectrum, moved_pair over the consecutive
    pairs of rigid_series(FRAME, dx, dy), averaged; a correct compensation reads the 8-bit rounding (~1/3) alone."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load
    try:
        dx, dy = (float(v) for v in arg.split(","))
    except ValueError:
        dx = dy = float("nan")
    if not (math.isfinite(dx) and math.isfinite(dy)):
        raise Refused(f"metric «flickermovedrigid:{arg}» needs flickermovedrigid:<dx>,<dy> (px per frame)")
    path = os.path.join(run, frame + ".png")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    frames = rigid_series(load(path), dx, dy)
    names = [f"{frame}.png shifted {i} x ({dx:g}, {dy:g}) px" for i in range(len(frames))]
    pairs = [moved_pair(frames[i], frames[i - 1], names[i], names[i - 1]) for i in range(1, len(frames))]
    return sum(pairs) / len(pairs)


# Sharpness and matched-sharpness numbers (design S:/aftmp/DESIGN-GRASS-IDEAL-ROOT.md D1, D5-D7). A block number of a
# moving series (flickerblock, flickermoved) grows with the picture's sharpness as much as with its instability: a
# sharper resolve of the same path reads higher. So a series is gated against another at EQUAL sharpness (the sharper
# one blurred down), and an absolute ceiling is gated at a stated sharpness, with a sharpness gate beside it. The
# instrument itself has no floor that depends on the spectrum (S:/aftmp/DESIGN-GRASS-IDEAL-ROOT-2.md D1, Q5); the
# matching stays because the amplitude of a ripple grows with the contrast of the detail it moves, not because of a floor.
# Lag 1 reads sharpness, not drift (design S:/aftmp/DESIGN-GRASS-FLICKER-FINAL.md D1, Q2): the converged reference of
# GRASS-ZERO read 5.130 against 1.233 for the realtime pan it bounds, and at equal sharpness the pan still read calmer
# than its converged reference (flickermovedmatched -1.76, -1.91; scn-1207-131145, 145216). The lag kinds (flickermovedlag, flickermovedlagexcess) read drift: frame i
# against frame i - n, n = 9 at a Spin 0.02 turn = 3.97 px at the frame centre, a whole number of pixels, where a
# converged series reads the ruler's floor (0.035-0.039 per unit of sharp: bare ground and the held reference alike)
# and a resolve whose picture drifts reads the drift. Only on LAG_COLUMNS, the centre third: off the centre a yaw turn
# travels further (5.9 px at the edge at FOV 70), the travel is fractional again and the meter's own resampling
# inflates a converged series - the held reference reads 2.201 on the centre third and 3.329 on the whole frame, while
# realtime series move by under 5 % (scn-1207-145216, scn-1207-143303). The centre third keeps the travel within
# 5.4 % of the centre's.
MATCH_SIGMA_MAX = 3.0   # px: the widest gaussian the matching tries
MATCH_STEPS = 20        # bisection steps of the gaussian's sigma over 0..MATCH_SIGMA_MAX
MATCH_AT = 2.0 / 3.0    # the series' frame whose sharpness is matched: two thirds along it (10 of 0..15)


def laplacian(lum):
    """Mean |4 L - up - down - left - right| over the interior of a luminance array (crawl.py's `lap`)."""
    return float(abs(4 * lum[1:-1, 1:-1] - lum[:-2, 1:-1] - lum[2:, 1:-1] - lum[1:-1, :-2] - lum[1:-1, 2:]).mean())


def sharp_of(rgb, box=None):
    """`sharp` of an RGB frame array: the Laplacian of its luminance (0-255 levels) over the centre half (rows H/4 ..
    3H/4, columns W/4 .. 3W/4); with box = (x0, y0, x1, y1), `sharpband`: columns x0 W .. x1 W, rows y0 H .. y1 H
    (fractions from the top-left; the two-number band r0, r1 is the box (1/8, r0, 7/8, r1), crawl.py's far 0.02-0.30
    and near 0.55-0.95 bands)."""
    import numpy as np
    lum = np.asarray(luma(rgb), dtype=np.float64)
    h, w = lum.shape
    if box is None:
        part = lum[h // 4:3 * h // 4, w // 4:3 * w // 4]
    else:
        # the right edge counts from the right (W - int((1 - x1) W)), so the band's 7W/8 stays W - W // 8 exactly
        part = lum[int(box[1] * h):int(box[3] * h), int(box[0] * w):w - int((1.0 - box[2]) * w)]
    if part.shape[0] < 3 or part.shape[1] < 3:
        raise Refused(f"a {w}x{h} frame holds no 3x3 neighbourhood in the measured region")
    return laplacian(part)


SHARP_WHOLE = (0.0, 0.0, 1.0, 1.0)  # `sharp:<frame>`'s region: the whole frame (the edge row and column excluded)


def sharp_ratio(run, frame, truth, load):
    """`sharp:<truth>`: the whole-frame Laplacian of FRAME.png over that of <truth>.png of the same run (load: the
    PNG reader sharp_metric imported)."""
    if truth == frame:
        raise Refused(f"metric «sharp:{truth}» names the measured frame itself: the ratio is always 1")
    values = []
    for name in (frame, truth):
        path = os.path.join(run, name + ".png")
        if not os.path.isfile(path):
            raise Refused(f"{path} does not exist")
        values.append(sharp_of(load(path), SHARP_WHOLE))
    if values[1] <= 0.0:
        raise Refused(f"{truth}.png has no detail (sharp 0): nothing to measure {frame} against")
    return values[0] / values[1]


def sharp_metric(run, frame, kind, arg):
    """sharp / sharp:<frame> / sharpband:<r0>,<r1> / sharpband:<x0>,<y0>,<x1>,<y1> of FRAME.png."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load
    box = None
    if kind == "sharp":
        if arg:
            return sharp_ratio(run, frame, arg, load)
    else:
        try:
            values = tuple(float(v) for v in arg.split(","))
        except ValueError:
            values = ()
        if len(values) == 2:
            box = (0.125, values[0], 0.875, values[1])
        elif len(values) == 4:
            box = values
        if box is None or not (0.0 <= box[0] < box[2] <= 1.0 and 0.0 <= box[1] < box[3] <= 1.0):
            raise Refused(f"metric «sharpband:{arg}» needs sharpband:<r0>,<r1> (rows, 0 <= r0 < r1 <= 1, columns "
                          "W/8..7W/8) or sharpband:<x0>,<y0>,<x1>,<y1> (a box, 0 <= x0 < x1 <= 1, 0 <= y0 < y1 <= 1); "
                          "fractions of the width and height from the top-left")
    path = os.path.join(run, frame + ".png")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    return sharp_of(load(path), box)


def gaussian(rgb, sigma):
    """An RGB frame array blurred by a separable gaussian of `sigma` px (radius 4 sigma, mirrored edges, as
    scipy.ndimage.gaussian_filter), rounded back to 8-bit levels: what a softer resolve of the same frame would store."""
    import numpy as np
    if sigma <= 0.0:
        return rgb
    r = max(1, int(4.0 * sigma + 0.5))
    x = np.arange(-r, r + 1, dtype=np.float64)
    k = np.exp(-0.5 * (x / sigma) ** 2)
    k /= k.sum()
    f = np.asarray(rgb, dtype=np.float64)
    h, w = f.shape[:2]
    p = np.pad(f, ((r, r), (0, 0), (0, 0)), mode="symmetric")
    f = sum(k[i] * p[i:i + h] for i in range(2 * r + 1))
    p = np.pad(f, ((0, 0), (r, r), (0, 0)), mode="symmetric")
    f = sum(k[i] * p[:, i:i + w] for i in range(2 * r + 1))
    return np.clip(np.rint(f), 0, 255).astype(np.int16)


def matched_index(start, last):
    """The index of the frame two thirds along the block <start> .. <last> (10 of 0..15)."""
    return start + int(round((last - start) * MATCH_AT))


def sigma_to(rgb, target, name):
    """The gaussian sigma (bisection over 0..MATCH_SIGMA_MAX, MATCH_STEPS steps) that brings sharp(rgb) down to
    `target`; a frame softer than the target, or sharper even at the widest sigma, is Refused with both numbers."""
    have = sharp_of(rgb)
    if have < target:
        raise Refused(f"{name} has sharp {have:.4g}, softer than the {target:.4g} it is to be measured at")
    widest = sharp_of(gaussian(rgb, MATCH_SIGMA_MAX))
    if widest > target:
        raise Refused(f"{name} has sharp {have:.4g}; even a gaussian of {MATCH_SIGMA_MAX} px leaves {widest:.4g}, "
                      f"over the {target:.4g} it is to be measured at")
    lo, hi = 0.0, MATCH_SIGMA_MAX
    for _ in range(MATCH_STEPS):
        mid = 0.5 * (lo + hi)
        if sharp_of(gaussian(rgb, mid)) > target:
            lo = mid
        else:
            hi = mid
    return 0.5 * (lo + hi)


def at_metric(run, frame, arg, kind):
    """flickerblockat / flickermovedat: the block <first> .. FRAME blurred (one sigma for every frame) until its
    frame two thirds along reads sharp <sharp>, then flickerblock / flickermoved of it."""
    first, _, level = arg.partition(",")
    try:
        target = float(level)
    except ValueError:
        target = -1.0
    if not first or target <= 0.0:
        raise Refused(f"metric «{kind}» needs {kind}:<first>,<sharp> (sharp > 0)")
    stem, start, last = block_indexes(frame, first, kind)
    frames = load_series(run, stem, start, last)
    at = matched_index(start, last)
    sigma = sigma_to(frames[at - start], target, f"{stem}_{at}.png")
    frames = [gaussian(f, sigma) for f in frames]
    if kind == "flickerblockat":
        return block_flicker(frames, "flickerblock")
    return moved_series(frames, [f"{stem}_{i}.png (blurred {sigma:.3f} px)" for i in range(start, last + 1)])


def moved_matched_metric(run, frame, arg):
    """flickermovedmatched: flickermoved of <first> .. FRAME minus flickermoved of <ref stem> on the same indexes, the
    sharper of the two blocks blurred (one sigma for all its frames) to the other's sharpness at the frame two thirds
    along."""
    kind = "flickermovedmatched"
    first, _, ref = arg.partition(",")
    if not first or not ref or "," in ref or ref.rpartition("_")[2].isdigit():
        raise Refused(f"metric «{kind}» needs {kind}:<first>,<ref stem> (the reference takes the indices of <first>)")
    stem, start, last = block_indexes(frame, first, kind)
    if ref == stem:
        raise Refused(f"{kind} of block {stem} against itself is always 0")
    mine = load_series(run, stem, start, last)
    theirs = load_series(run, ref, start, last)
    if mine[0].shape != theirs[0].shape:
        raise Refused(f"{ref}_{start}.png has another size than {stem}_{start}.png")
    at = matched_index(start, last) - start
    mine_sharp, theirs_sharp = sharp_of(mine[at]), sharp_of(theirs[at])
    if mine_sharp > theirs_sharp:
        sigma = sigma_to(mine[at], theirs_sharp, f"{stem}_{start + at}.png")
        mine = [gaussian(f, sigma) for f in mine]
    elif theirs_sharp > mine_sharp:
        sigma = sigma_to(theirs[at], mine_sharp, f"{ref}_{start + at}.png")
        theirs = [gaussian(f, sigma) for f in theirs]
    indexes = range(start, last + 1)
    return moved_series(mine, [f"{stem}_{i}.png" for i in indexes]) - \
        moved_series(theirs, [f"{ref}_{i}.png" for i in indexes])


def lag_args(kind, arg, with_ref):
    """(first, n, ref stem or None) of flickermovedlag:<first>,<n> / flickermovedlagexcess:<first>,<n>,<ref>."""
    parts = arg.split(",")
    usage = f"{kind}:<first>,<n>" + (",<ref stem>" if with_ref else "")
    if len(parts) != (3 if with_ref else 2) or not parts[0] or not parts[1].isdigit() or int(parts[1]) < 1 \
            or (with_ref and (not parts[2] or parts[2].rpartition("_")[2].isdigit())):
        raise Refused(f"metric «{kind}:{arg}» needs {usage}: n >= 1 frames apart"
                      + ("; the reference is a stem, it takes the indices of <first>" if with_ref else ""))
    return parts[0], int(parts[1]), parts[2] if with_ref else None


def lag_block(run, stem, start, last, n, kind):
    """The block <stem>_<start> .. <stem>_<last> (RGB arrays) and its frame names; a block of n frames or fewer holds
    no pair n apart and is Refused, a missing frame is Refused by load_series."""
    if last - start < n:
        raise Refused(f"{kind} at lag {n} needs {n + 1} frames or more; {stem}_{start} .. {stem}_{last} holds "
                      f"{last - start + 1}")
    return load_series(run, stem, start, last), [f"{stem}_{i}.png" for i in range(start, last + 1)]


def lag_metric(run, frame, arg):
    """flickermovedlag:<first>,<n>: moved_series of <first> .. FRAME at lag n on LAG_COLUMNS."""
    kind = "flickermovedlag"
    first, n, _ = lag_args(kind, arg, False)
    stem, start, last = block_indexes(frame, first, kind)
    frames, names = lag_block(run, stem, start, last, n, kind)
    return moved_series(frames, names, n, LAG_COLUMNS)


def lag_excess_metric(run, frame, arg):
    """flickermovedlagexcess:<first>,<n>,<ref>: flickermovedlag of <first> .. FRAME minus flickermovedlag of <ref> on
    the same indices scaled by sharp(series) / sharp(ref), both sharp on LAG_COLUMNS of the frame two thirds along:
    the reference's drift brought to the series' contrast (a ripple's amplitude grows with the contrast it moves)."""
    kind = "flickermovedlagexcess"
    first, n, ref = lag_args(kind, arg, True)
    return lag_excess(run, frame, kind, first, n, ref, lambda frames: column_window(frames, LAG_COLUMNS), sharp_of,
                      "the centre third")


def lag_excess_band_metric(run, frame, arg):
    """flickermovedlagexcessband:<first>,<n>,<ref>,<r0>,<r1>: flickermovedlagexcess on the rows floor(r0 H) ..
    floor(r1 H) of the LAG_COLUMNS window, both sharp the Laplacian of that whole band of the frame two thirds along.
    r0, r1 are read exactly (Fraction of the text: 0.167 of 657 rows is row 109); a band of fewer than
    LAG_BAND_MIN_ROWS rows is Refused."""
    import numpy as np
    kind = "flickermovedlagexcessband"
    parts = arg.split(",")
    usage = f"{kind}:<first>,<n>,<ref stem>,<r0>,<r1> with 0 <= r0 < r1 <= 1"
    if len(parts) != 5:
        raise Refused(f"metric «{kind}:{arg}» needs {usage}")
    first, n, ref = lag_args(kind, ",".join(parts[:3]), True)
    try:
        r0, r1 = Fraction(parts[3]), Fraction(parts[4])
    except (ValueError, ZeroDivisionError):
        raise Refused(f"metric «{kind}:{arg}» needs {usage}") from None
    if not 0 <= r0 < r1 <= 1:
        raise Refused(f"metric «{kind}:{arg}» needs {usage}")

    def band(frames):
        h = frames[0].shape[0]
        y0, y1 = math.floor(r0 * h), math.floor(r1 * h)
        if y1 - y0 < LAG_BAND_MIN_ROWS:
            raise Refused(f"{kind} band {parts[3]} .. {parts[4]} of a {h}-row frame holds rows {y0} .. {y1}: "
                          f"{y1 - y0}, fewer than {LAG_BAND_MIN_ROWS}")
        return [f[y0:y1] for f in column_window(frames, LAG_COLUMNS)]

    return lag_excess(run, frame, kind, first, n, ref, band,
                      lambda rgb: laplacian(np.asarray(luma(rgb), dtype=np.float64)),
                      f"rows {parts[3]} .. {parts[4]} of the centre third")


def lag_excess(run, frame, kind, first, n, ref, window, sharp, where):
    """The lag excess of the block <first> .. FRAME over <ref> on the same indices, both cut by `window` (RGB frame
    arrays -> the measured part of each): moved_series at lag n of the series minus that of the reference times
    sharp(series) / sharp(ref), `sharp` read on the cut frame two thirds along; `where` names the window in a refusal."""
    stem, start, last = block_indexes(frame, first, kind)
    if ref == stem:
        raise Refused(f"{kind} of block {stem} against itself is always 0")
    mine, mine_names = lag_block(run, stem, start, last, n, kind)
    theirs, theirs_names = lag_block(run, ref, start, last, n, kind)
    if mine[0].shape != theirs[0].shape:
        raise Refused(f"{ref}_{start}.png has another size than {stem}_{start}.png")
    mine, theirs = window(mine), window(theirs)
    at = matched_index(start, last) - start
    mine_sharp = sharp(mine[at])
    theirs_sharp = sharp(theirs[at])
    if theirs_sharp <= 0.0:
        raise Refused(f"{ref}_{start + at}.png reads sharp 0 on {where}: a flat reference scales nothing")
    return moved_series(mine, mine_names, n) - moved_series(theirs, theirs_names, n) * mine_sharp / theirs_sharp


def halo_metric(run, frame, arg):
    """halo:<ref>: the mean over FRAME of how far its luminance leaves the 3x3 range of <ref>'s (same run, same view):
    max(L - max3x3(Lref), 0) + max(min3x3(Lref) - L, 0), 0-255 levels. Ringing of a resolve (bright and dark rims along
    blades against the sky) reads here; a resolve within the reference's local range reads ~0."""
    import numpy as np
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load
    if not arg:
        raise Refused("metric «halo» needs an argument: halo:<frame>")
    if arg == frame:
        raise Refused(f"halo of {frame} against itself is always 0")
    paths = [os.path.join(run, name + ".png") for name in (frame, arg)]
    for path in paths:
        if not os.path.isfile(path):
            raise Refused(f"{path} does not exist")
    lum, ref = (np.asarray(luma(load(path)), dtype=np.float64) for path in paths)
    if lum.shape != ref.shape:
        raise Refused(f"{paths[1]} has another size than {frame}.png")
    h, w = ref.shape
    p = np.pad(ref, 1, mode="edge")
    near = np.stack([p[dy:dy + h, dx:dx + w] for dy in range(3) for dx in range(3)])
    over = np.maximum(lum - near.max(axis=0), 0.0)
    under = np.maximum(near.min(axis=0) - lum, 0.0)
    return float((over + under).mean())


def bandstep_metric(run, frame, arg):
    """bandstep:x0,y0,x1,y1 - the sharpest step between two adjacent bands of rows of FRAME.png's column band."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load, np

    usage = "metric «bandstep» needs a region: bandstep:<x0>,<y0>,<x1>,<y1> (fractions of the frame, x0 < x1, y0 < y1)"
    try:
        x0, y0, x1, y1 = (float(v) for v in arg.split(","))
    except ValueError:
        raise Refused(usage)
    if not (0.0 <= x0 < x1 <= 1.0 and 0.0 <= y0 < y1 <= 1.0):
        raise Refused(f"{usage}; got {arg}")
    path = os.path.join(run, frame + ".png")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    rgb = load(path).astype(np.float64)
    h, w = rgb.shape[0], rgb.shape[1]
    band = max(2, int(round(40.0 * h / 1080.0)))
    c0, c1 = int(round(x0 * w)), int(round(x1 * w))
    first, stop = int(round(y0 * h)) + band, int(round(y1 * h)) - band
    if c1 <= c0 or stop <= first:
        raise Refused(f"bandstep:{arg} on a {w}x{h} frame holds no two {band}-row bands in columns {c0}..{c1}")
    rows = (rgb[:, c0:c1, :3] @ np.array(REC709)).mean(axis=1)
    sums = np.concatenate(([0.0], np.cumsum(rows)))
    y = np.arange(first, stop)
    above = (sums[y] - sums[y - band]) / band
    below = (sums[y + band] - sums[y]) / band
    return float(np.abs(above - below).max())


# hueband: a pixel counts when its YIQ I (stored 0-255 values over 255) exceeds this - the warm side, where the hue
# angle atan2(Q, I) is defined and stays inside (-pi/2, pi/2), so a plain mean of angles does not wrap.
HUEBAND_MIN_I = 0.02
# hueband: a band reads only with at least this many such pixels; a band of sky or blades alone is skipped.
HUEBAND_MIN_PIXELS = 200
# YIQ rows of the stored R, G, B (NTSC; the same matrix LandscapeSurface.glslh rotates the macro hue with).
YIQ_I = (0.596, -0.274, -0.322)
YIQ_Q = (0.211, -0.523, 0.312)


def hueband_metric(run, frame, arg):
    """hueband:x0,y0,x1,y1 - the spread of the mean YIQ hue angle between bands of rows of FRAME.png's box."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from frames_triage import load, np

    usage = "metric «hueband» needs a region: hueband:<x0>,<y0>,<x1>,<y1> (fractions of the frame, x0 < x1, y0 < y1)"
    try:
        x0, y0, x1, y1 = (float(v) for v in arg.split(","))
    except ValueError:
        raise Refused(usage)
    if not (0.0 <= x0 < x1 <= 1.0 and 0.0 <= y0 < y1 <= 1.0):
        raise Refused(f"{usage}; got {arg}")
    path = os.path.join(run, frame + ".png")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    rgb = load(path).astype(np.float64) / 255.0
    h, w = rgb.shape[0], rgb.shape[1]
    band = max(2, int(round(40.0 * h / 1080.0)))
    c0, c1 = int(round(x0 * w)), int(round(x1 * w))
    r0, r1 = int(round(y0 * h)), int(round(y1 * h))
    box = rgb[r0:r1, c0:c1, :3]
    i = box @ np.array(YIQ_I)
    q = box @ np.array(YIQ_Q)
    angles = []
    for top in range(0, r1 - r0 - band + 1, band):
        bi, bq = i[top:top + band], q[top:top + band]
        warm = bi > HUEBAND_MIN_I
        if int(warm.sum()) >= HUEBAND_MIN_PIXELS:
            angles.append(float(np.arctan2(bq[warm], bi[warm]).mean()))
    if len(angles) < 2:
        raise Refused(f"hueband:{arg} on a {w}x{h} frame holds {len(angles)} band(s) of {band} rows with "
                      f">= {HUEBAND_MIN_PIXELS} pixels of I > {HUEBAND_MIN_I}; a spread needs two")
    return float(max(angles) - min(angles))


def editor_log_lines(run):
    """RUN_DIR/editor.log's lines; a run without one cannot be measured."""
    path = os.path.join(run, "editor.log")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read().splitlines()


def peak_metric(run):
    """The largest N of the run's editor.log lines `[run_capped] ... peak=N MB` (one per editor of the run)."""
    peaks = [m.group(1) for line in editor_log_lines(run)
             for m in [re.search(r"\[run_capped\].*\bpeak=(\d+(?:\.\d+)?) MB", line)] if m]
    if not peaks:
        raise Refused("editor.log holds no `[run_capped] ... peak=N MB` line")
    return max(float(p) for p in peaks)


MIGRATE_TAG = "[AssetMigrate]"  # AssetMigrate.hpp kMigrationLogTag
MIGRATE_FIELDS = ("closure", "written", "identical", "rewritten", "missing", "guid-mismatch", "bytes", "refused")


def migrate_metric(run, arg):
    """<field> of the n-th `[AssetMigrate] root=... closure=N ... bytes=B[ refused=C first=<reason>]` line."""
    field, _, nth = arg.partition(":")
    if field not in MIGRATE_FIELDS or not nth.isdigit() or int(nth) < 1:
        raise Refused(f"metric «migrate» takes migrate:<field>:<n>, <field> one of {', '.join(MIGRATE_FIELDS)}, "
                      "<n> from 1")
    n = int(nth)
    found = [line.split(MIGRATE_TAG, 1)[1] for line in editor_log_lines(run) if MIGRATE_TAG in line]
    if len(found) < n:
        raise Refused(f"editor.log holds {len(found)} `{MIGRATE_TAG}` line(s), line {n} was asked")
    # the refusal reason after ` first=` is free text: no field is read from it
    line = found[n - 1].split(" first=", 1)[0]
    m = re.search(rf"(?:^|\s){re.escape(field)}=(\d+)(?=\s|$)", line)
    if not m:
        raise Refused(f"`{MIGRATE_TAG}` line {n} has no «{field}=»: {line.strip()[:200]}")
    return float(m.group(1))


BOOT_REPORT_HPP = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "Desert", "Desert", "Source",
                               "Engine", "Core", "BootReport.hpp")


PAWN_PROBE_TAG = "[PawnProbe] "  # Engine/Gameplay/PawnControl.hpp PawnProbe::Report


def pawn_metric(run, frame, arg):
    """pawn:<key>: <key> of the last `[PawnProbe] <FRAME> key=value ...` line of RUN/editor.log."""
    if not arg:
        raise Refused("metric «pawn» needs an argument: pawn:<key>")
    fields = None
    for line in editor_log_lines(run):
        if PAWN_PROBE_TAG not in line:
            continue
        words = line.split(PAWN_PROBE_TAG, 1)[1].split()
        if words and words[0] == frame:
            fields = dict(w.split("=", 1) for w in words[1:] if "=" in w)
    if fields is None:
        raise Refused(f"editor.log has no `{PAWN_PROBE_TAG}{frame} ...` line: the scenario did not call "
                      f"PawnProbe.report('{frame}') before the frame")
    if arg not in fields:
        raise Refused(f"the `{PAWN_PROBE_TAG}{frame}` line has no «{arg}=» ({', '.join(fields) or 'no keys'})")
    try:
        value = float(fields[arg])
    except ValueError:
        raise Refused(f"pawn:{arg} of {frame} is «{fields[arg]}», not a number")
    if not math.isfinite(value):
        raise Refused(f"pawn:{arg} of {frame} is «{fields[arg]}», not a finite number")
    return value


def boot_report_keys():
    """kBootReportKeys, read from the header that defines them (one list: the C++ writer's)."""
    with open(BOOT_REPORT_HPP, encoding="utf-8") as f:
        m = re.search(r"kBootReportKeys\s*=\s*\{(.*?)\}", f.read(), re.S)
    if not m:
        raise Refused(f"{BOOT_REPORT_HPP} declares no kBootReportKeys")
    return re.findall(r'"([^"]+)"', m.group(1))


def boot_metric(run, frame, arg):
    """boot:<key>: the number <key> of RUN/FRAME.boot.txt (Core/BootReport.hpp: one key=value per line)."""
    keys = boot_report_keys()
    if arg not in keys:
        raise Refused(f"metric «boot» takes boot:<key>, <key> one of {', '.join(keys)}")
    path = os.path.join(run, frame + ".boot.txt")
    if not os.path.isfile(path):
        raise Refused(f"no boot report {path}: the step `runtime-boot {frame} ...` did not write one")
    with open(path, encoding="utf-8") as f:
        values = dict(line.strip().split("=", 1) for line in f if "=" in line)
    if arg not in values:
        raise Refused(f"{path} has no «{arg}=» line")
    try:
        return float(values[arg])
    except ValueError:
        raise Refused(f"{path}: «{arg}={values[arg]}» is a name, not a number a threshold can compare")


# ControlService.cpp ServiceChannel: a stretch of uncounted settling frames opens with NOT_SETTLED and closes with
# SETTLED_AFTER; SceneRenderer.cpp's view reset (a camera cut) says HISTORY_RESET.
HISTORY_RESET = "temporal history reset over"
NOT_SETTLED = "[Control] measure: the editor is not settled"
SETTLED_AFTER = re.compile(r"\[Control\] measure: settled after (\d+) uncounted frame\(s\)")


def settle_metric(run, arg):
    """settle:after-cut: every settling stretch after the last view reset, summed, in uncounted frames."""
    if arg != "after-cut":
        raise Refused(f"metric «settle:{arg}» is not settle:after-cut")
    lines = editor_log_lines(run)
    resets = [i for i, line in enumerate(lines) if HISTORY_RESET in line]
    if not resets:
        raise Refused(f"editor.log holds no `{HISTORY_RESET}` line: the run made no camera cut to settle after")
    stretches, open_stretch = [], False
    for line in lines[resets[-1] + 1:]:
        if NOT_SETTLED in line:
            open_stretch = True
            continue
        m = SETTLED_AFTER.search(line)
        if m:
            stretches.append(int(m.group(1)))
            open_stretch = False
    if open_stretch:
        raise Refused("the editor is not settled after the last camera cut: a `not settled` line has no "
                      "`settled after N uncounted frame(s)` after it")
    return float(sum(stretches))


def measure(run, frame, metric, k, root):
    name = re.split(r"[:#]", metric, maxsplit=1)[0]
    if name in TONE_METRICS:
        return tone_metric(run, frame, name, metric[len(name):])
    kind, _, arg = metric.partition(":")
    if kind == "migrate":
        return migrate_metric(run, arg)
    if kind == "boot":
        return boot_metric(run, frame, arg)
    if kind == "pawn":
        return pawn_metric(run, frame, arg)
    if kind == "peak-mb":
        if arg:
            raise Refused("metric «peak-mb» takes no argument")
        return peak_metric(run)
    if kind == "log-count":
        if not arg:
            raise Refused("metric «log-count» needs an argument: log-count:<text>")
        return float(sum(1 for line in editor_log_lines(run) if arg in line))
    if kind == "settle":
        return settle_metric(run, arg)
    if kind == "profile":
        return profile_metric(run, arg, k)
    if kind in ("fly", "lwc"):
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import fly_metrics
        try:
            return fly_metrics.measure(run, metric)
        except fly_metrics.Refused as e:
            raise Refused(str(e))
    if kind in ("flickerblock", "flickerblockmin"):
        if not arg:
            raise Refused(f"metric «{kind}» needs an argument: {kind}:<first>")
        return block_metric(run, frame, arg, kind)
    if kind == "changed":
        return changed_metric(run, frame, arg)
    if kind == "flickerexcess":
        return excess_metric(run, frame, arg, kind, lambda f, s: block_metric(run, f, s, "flickerblock"))
    if kind in ("shiftcv", "shiftratio", "shiftmean"):
        return shift_metric(run, frame, kind, arg)
    if kind == "flickermoved":
        if not arg:
            raise Refused("metric «flickermoved» needs an argument: flickermoved:<first>")
        return moved_metric(run, frame, arg)
    if kind == "flickermovedexcess":
        return moved_excess_metric(run, frame, arg)
    if kind == "flickermovedmatched":
        return moved_matched_metric(run, frame, arg)
    if kind == "flickermovedrigid":
        return rigid_metric(run, frame, arg)
    if kind == "flickermovedlag":
        return lag_metric(run, frame, arg)
    if kind == "flickermovedlagexcess":
        return lag_excess_metric(run, frame, arg)
    if kind == "flickermovedlagexcessband":
        return lag_excess_band_metric(run, frame, arg)
    if kind in ("flickerblockat", "flickermovedat"):
        return at_metric(run, frame, arg, kind)
    if kind in ("sharp", "sharpband"):
        if kind == "sharp" and metric != "sharp" and not arg:
            raise Refused("metric «sharp:» names no frame: sharp (the centre half) or sharp:<frame> (the ratio)")
        return sharp_metric(run, frame, kind, arg)
    if kind == "halo":
        return halo_metric(run, frame, arg)
    if kind == "bandstep":
        return bandstep_metric(run, frame, arg)
    if kind == "hueband":
        return hueband_metric(run, frame, arg)
    if kind == "sparkle":
        if not arg:
            raise Refused("metric «sparkle» needs an argument: sparkle:<stem>[_<first>]")
        return sparkle_metric(run, frame, arg)
    if kind == "sparkleexcess":
        return sparkle_excess_metric(run, frame, arg)
    if kind == "posepop":
        return posepop_metric(run, frame, arg)
    if kind in ("mean", "max", "stripes", "ref", "refmax", "flicker", "flickermax"):
        if kind in ("mean", "max", "stripes") and arg:
            raise Refused(f"metric «{kind}» takes no argument")
        return image_metric(run, frame, kind, arg, root)
    if kind in ("hdr-ref", "hdr-flicker", "hdr-flickerblock"):
        return hdr_metric(run, frame, kind, arg, root)
    raise Refused(f"unknown metric «{kind}» (mean, max, stripes, p5, luma, below:, sat, greenred, ref:, refmax:, flicker:, flickermax:, flickerblock:, flickerblockmin:, changed:, "
                  "flickerexcess:, shiftcv:, shiftratio:, shiftmean:, flickermoved:, flickermovedexcess:, flickermovedmatched:, flickermovedrigid:, flickermovedlag:, "
                  "flickermovedlagexcess:, flickermovedlagexcessband:, flickerblockat:, flickermovedat:, "
                  "sharp, sharp:, sharpband:, bandstep:, hueband:, halo:, sparkle:, sparkleexcess:, posepop:, hdr-ref:, hdr-flicker:, hdr-flickerblock:, profile:, peak-mb, log-count:, "
                  "migrate:, boot:, pawn:, fly:, lwc:, settle:after-cut)")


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
