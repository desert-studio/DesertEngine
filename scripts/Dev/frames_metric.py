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
  flickerblock:<first>        mean of flicker over the consecutive pairs of a block, <first> to FRAME (<name>_<i> to
                              <name>_<j>, i < j: the j - i pairs <name>_<k> against <name>_<k-1>); one pair's flicker
                              is not a measure of a resolve, a block of them is
  flickerblockmin:<first>     the smallest flicker over the same pairs: a duplicate shot anywhere in the block (a
                              capture of a frame an earlier shot already saw) reads near 0 and lowers flickerblock
  profile:frame-ms            wall ms of a frame in the `profile-dump` taken before FRAME was shot
  profile:gpu-frame-ms        GPU ms of a frame in that dump
  profile:device-local-mb     device-local memory in that dump, MB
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
DUMP_TABLES_END = "[Profiler] ---- "  # the next section (GPU per pass) or `---- end ----` closes the first table
MARK = "[Profiler] "
FRAME_LEVEL = {
    "frame-ms": re.compile(r"Frame \(wall\) ([0-9.]+) ms"),
    "gpu-frame-ms": re.compile(r"GPU frame ([0-9.]+) ms"),
    "device-local-mb": re.compile(r"device-local ([0-9.]+) MB"),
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
    if not scope:
        rx = FRAME_LEVEL.get(column)
        if rx is None:
            raise Refused(f"profile:{column} is not a frame-level value ({', '.join(FRAME_LEVEL)}); a table cell is "
                          "profile:<column>:<scope>")
        for line in lines:
            m = rx.search(line)
            if m:
                return float(m.group(1))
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


def measure(run, frame, metric, k, root):
    kind, _, arg = metric.partition(":")
    if kind == "profile":
        return profile_metric(run, arg, k)
    if kind in ("flickerblock", "flickerblockmin"):
        if not arg:
            raise Refused(f"metric «{kind}» needs an argument: {kind}:<first>")
        return block_metric(run, frame, arg, root, kind)
    if kind in ("mean", "max", "ref", "refmax", "flicker", "flickermax"):
        if kind in ("mean", "max") and arg:
            raise Refused(f"metric «{kind}» takes no argument")
        return image_metric(run, frame, kind, arg, root)
    raise Refused(f"unknown metric «{kind}» (mean, max, ref:, refmax:, flicker:, flickermax:, flickerblock:, flickerblockmin:, profile:)")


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
