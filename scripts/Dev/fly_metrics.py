#!/usr/bin/env python3
"""fly_metrics.py RUN_DIR [METRIC] | --noise RUN1 RUN2 — the fly measure of a scenario run (GOALS 6, WP-STRESS-FLY).

Reads RUN_DIR/editor.log: the `[FrameLog]` rows the editor's FrameLogRecorder writes (format: the contract
Editor/Source/Editor/Core/FrameLogFormat.hpp, `v1`) and the `[LWC]` lines of `lwc-probe`
(Editor/Source/Editor/Core/LwcProbe.hpp, LwcProbe::Line); RUN_DIR/scenario.scn (play_scenario's copy) gives the
`advance` seconds each segment asked for. METRIC is one of:
  fly:hitch-ms:<seg>    X: the worst cpu_ms of the segment's `flight` frames (hold frames never count)
  fly:p99-ms:<seg>      the 99th percentile (nearest rank) of the same frames' cpu_ms
  fly:popin-m:<seg>     Y: the nearest activation of the segment that was in view and carried records, metres from
                        the camera to the unit's box; no such activation prints inf (nothing popped in view)
  fly:valid:<seg>       1 when the measure exists and is whole: one begin and one end, the end's counts equal the
                        rows read, and the flight rows are >= 0.9 x the frames the segment's `advance` seconds step
                        (seconds / ShotOptions::PlayStepSeconds 1/60 s; a log whose smallest sim_s increment is
                        another step is refused); else 0
  lwc:render-mm[:<id>]  the render round trip error of the last `[LWC]` line (of entity <id>), mm
  lwc:physics-mm[:<id>] the physics error of the same line, mm
With no METRIC it prints X, p99, Y and valid per segment. --noise prints |dX| and |dY| per segment of two runs of
the same scenario: the measure is valid when both stay under a third of their threshold (GOALS 6).
Prints the number alone and exits 0; prints `fly_metrics: <reason>` and exits 2 when it cannot be measured.
"""
import math
import os
import re
import sys

TAG = "[FrameLog]"
VERSION = "v1"
FRAME_COLUMNS = ("frame,phase,sim_s,x,y,z,cpu_ms,gpu_ms,stream_ms,activation_ms,live_records,loads_in_flight,"
                 "units_activated,asset_gpu_bytes").split(",")
ACTIVATION_COLUMNS = "frame,unit,records,distance_cm,in_view,ms".split(",")
VALID_SHARE = 0.9  # flight rows / frames the segment's advance stepped (design WP-STRESS-FLY, «Архитектура»)
# The play step of a channel-driven Play: Editor/Source/Editor/Core/ShotOptions.hpp PlayStepSeconds (1/60 s). The log's
# own smallest sim_s increment must equal it, or the rows are not one per stepped frame and the measure is refused.
PLAY_STEP_S = 1.0 / 60.0
STEP_TOLERANCE_S = 0.0002  # sim_s is printed with 4 decimals
LWC_TAG = "[LWC]"
LWC_LINE = re.compile(r"entity (\d+) at \S+ cm \(([-0-9.einfa]+) m from origin\) render ([-0-9.einfa]+) mm "
                      r"physics ([-0-9.einfa]+) mm drift ([-0-9.einfa]+) mm asleep ([01])")
STEP = re.compile(r"^\s*(Дано|Когда|Given|When)\s+(\S+)\s*(.*)$")


class Refused(Exception):
    pass


class Segment:
    def __init__(self, name):
        self.name = name
        self.begins = 0
        self.end = None          # (frames, flight, activations) of the `end` line
        self.frames = []         # dicts by FRAME_COLUMNS
        self.activations = []    # dicts by ACTIVATION_COLUMNS

    def flight(self):
        return [r for r in self.frames if r["phase"] == "flight"]


def read_log(run):
    path = os.path.join(run, "editor.log")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist")
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.readlines()


def parse_row(columns, csv, where):
    cells = csv.split(",")
    if "unit" in columns and len(cells) > len(columns):
        # The unit is the one text cell, and a cell unit's name holds a comma: DescribeResidencyUnit writes
        # "G0L0(3,-2)DL0". Every other cell is a number, so the unit is whatever lies between them.
        at = columns.index("unit")
        tail = len(columns) - at - 1
        cells = cells[:at] + [",".join(cells[at:len(cells) - tail])] + cells[len(cells) - tail:]
    if len(cells) != len(columns):
        raise Refused(f"{where}: {len(cells)} cells, the v1 columns are {len(columns)}")
    row = {}
    for name, cell in zip(columns, cells):
        if name in ("phase", "unit"):
            row[name] = cell
            continue
        try:
            row[name] = float(cell)
        except ValueError:
            raise Refused(f"{where}: column {name} is «{cell}», not a number")
    return row


def segments(lines):
    """Every `[FrameLog]` segment of the log by name. A row outside its begin/end, another version or other columns
    than the contract's are refusals: a measure read past them would be a number of something else."""
    found, open_ = {}, set()
    for n, line in enumerate(lines, 1):
        if TAG not in line:
            continue
        words = line.split(TAG, 1)[1].strip().split(" ")
        if len(words) < 2:
            raise Refused(f"editor.log:{n}: a {TAG} line without a segment")
        verb, name, rest = words[0], words[1], words[2:]
        where = f"editor.log:{n} ({verb} {name})"
        if verb == "begin":
            if rest[:1] != [VERSION] or len(rest) != 2 or rest[1].split(",") != FRAME_COLUMNS:
                raise Refused(f"{where}: begin is «{' '.join(rest)}», the reader knows {VERSION} {','.join(FRAME_COLUMNS)}")
            seg = found.setdefault(name, Segment(name))
            seg.begins += 1
            open_.add(name)
        elif verb in ("frame", "activation"):
            if name not in open_:
                raise Refused(f"{where}: a row outside the segment's begin/end")
            if len(rest) != 1:
                raise Refused(f"{where}: the row is not one csv")
            if verb == "frame":
                found[name].frames.append(parse_row(FRAME_COLUMNS, rest[0], where))
            else:
                found[name].activations.append(parse_row(ACTIVATION_COLUMNS, rest[0], where))
        elif verb == "end":
            if name not in open_:
                raise Refused(f"{where}: end without begin")
            m = re.fullmatch(r"frames (\d+) flight (\d+) activations (\d+)", " ".join(rest))
            if not m:
                raise Refused(f"{where}: end is «{' '.join(rest)}», not `frames <n> flight <n> activations <n>`")
            found[name].end = tuple(int(g) for g in m.groups())
            open_.discard(name)
        # any other verb (the recorder's `summary`) is not part of the measure
    return found


def segment(lines, name):
    found = segments(lines)
    if name not in found:
        raise Refused(f"editor.log has no `{TAG} begin {name}` (segments: {', '.join(found) or 'none'})")
    return found[name]


def advance_seconds(run, name):
    """The seconds the scenario's `advance` steps asked for between `frame-log begin <seg>` and `frame-log end <seg>`."""
    path = os.path.join(run, "scenario.scn")
    if not os.path.isfile(path):
        raise Refused(f"{path} does not exist (play_scenario copies the scenario into its run)")
    inside, seen, total = False, False, 0.0
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            m = STEP.match(line)
            if not m:
                continue
            verb, args = m.group(2), m.group(3).split()
            if verb == "frame-log" and args[1:2] == [name]:
                if args[0] == "begin":
                    inside, seen = True, True
                elif args[0] == "end":
                    inside = False
            elif verb == "advance" and inside:
                try:
                    total += float(args[0])
                except (IndexError, ValueError):
                    raise Refused(f"{path}:{n}: `advance` without seconds")
    if not seen:
        raise Refused(f"{path} has no `frame-log begin {name}` step")
    return total


def valid(run, lines, name):
    seg = segment(lines, name)
    if seg.begins != 1 or seg.end is None:
        return 0.0
    flight = seg.flight()
    if seg.end != (len(seg.frames), len(flight), len(seg.activations)):
        return 0.0  # the recorder wrote rows the log lost, or the other way round
    steps = [b["sim_s"] - a["sim_s"] for a, b in zip(flight, flight[1:]) if b["sim_s"] > a["sim_s"]]
    if not steps:
        return 0.0
    asked = advance_seconds(run, name)
    if asked <= 0.0:
        raise Refused(f"segment {name} asked no `advance`: no flight frame to measure")
    if abs(min(steps) - PLAY_STEP_S) > STEP_TOLERANCE_S:
        raise Refused(f"segment {name}: the smallest sim_s step of its flight rows is {min(steps):.4f} s, the play "
                      f"step is {PLAY_STEP_S:.4f} s (ShotOptions::PlayStepSeconds): the rows are not one per frame")
    return 1.0 if len(flight) >= VALID_SHARE * asked / PLAY_STEP_S else 0.0


def cpu_ms(lines, name):
    rows = sorted(r["cpu_ms"] for r in segment(lines, name).flight())
    if not rows:
        raise Refused(f"segment {name} has no flight frame")
    return rows


def popin_m(lines, name):
    seen = [a["distance_cm"] / 100.0 for a in segment(lines, name).activations
            if a["in_view"] == 1 and a["records"] > 0 and a["distance_cm"] >= 0.0]
    return min(seen) if seen else math.inf


def lwc(lines, field, entity):
    hits = []
    for line in lines:
        if LWC_TAG not in line:
            continue
        m = LWC_LINE.search(line.split(LWC_TAG, 1)[1])
        if not m:
            raise Refused(f"a {LWC_TAG} line is not LwcProbe::Line's: «{line.strip()[:160]}»")
        if entity is None or m.group(1) == entity:
            hits.append(m)
    if not hits:
        raise Refused(f"editor.log has no {LWC_TAG} line" + (f" of entity {entity}" if entity else ""))
    return float(hits[-1].group({"render-mm": 3, "physics-mm": 4}[field]))


def measure(run, metric):
    kind, _, rest = metric.partition(":")
    lines = read_log(run)
    if kind == "fly":
        what, _, name = rest.partition(":")
        if not name:
            raise Refused(f"«{metric}» names no segment: fly:{what or '<value>'}:<segment>")
        if what == "hitch-ms":
            return cpu_ms(lines, name)[-1]
        if what == "p99-ms":
            rows = cpu_ms(lines, name)
            return rows[max(0, math.ceil(0.99 * len(rows)) - 1)]
        if what == "popin-m":
            return popin_m(lines, name)
        if what == "valid":
            return valid(run, lines, name)
        raise Refused(f"unknown fly value «{what}» (hitch-ms, p99-ms, popin-m, valid)")
    if kind == "lwc":
        field, _, entity = rest.partition(":")
        if field not in ("render-mm", "physics-mm"):
            raise Refused(f"unknown lwc value «{field}» (render-mm, physics-mm)")
        return lwc(lines, field, entity or None)
    raise Refused(f"«{metric}» is neither fly: nor lwc:")


def table(run):
    lines = read_log(run)
    out = {}
    for name in segments(lines):
        row = {}
        for what in ("hitch-ms", "p99-ms", "popin-m", "valid"):
            try:
                row[what] = measure(run, f"fly:{what}:{name}")
            except Refused as e:
                row[what] = f"n/a ({e})"
        out[name] = row
    return out


def fmt(v):
    return f"{v:.6g}" if isinstance(v, float) else str(v)


def noise(run1, run2):
    a, b = table(run1), table(run2)
    shared = [s for s in a if s in b]
    if not shared:
        raise Refused(f"the two runs share no segment ({', '.join(a) or 'none'} / {', '.join(b) or 'none'})")
    out = []
    for s in shared:
        cells = []
        for label, what in (("X", "hitch-ms"), ("Y", "popin-m")):
            x, y = a[s][what], b[s][what]
            if not (isinstance(x, float) and isinstance(y, float)):
                cells.append(f"{label} n/a ({x if not isinstance(x, float) else y})")
                continue
            d = 0.0 if x == y else abs(x - y)  # inf == inf: neither run popped anything in view
            cells.append(f"{label} {fmt(x)} {fmt(y)} |d| {fmt(d)}")
        out.append(f"{s}  " + "  ".join(cells))
    return out


def main(argv):
    try:
        if argv[:1] == ["--noise"]:
            if len(argv) != 3 or not all(os.path.isdir(r) for r in argv[1:]):
                print(__doc__.strip().splitlines()[0])
                return 2
            print("\n".join(noise(argv[1], argv[2])))
            return 0
        if len(argv) not in (1, 2) or not os.path.isdir(argv[0]):
            print(__doc__.strip().splitlines()[0])
            return 2
        if len(argv) == 1:
            for name, row in table(argv[0]).items():
                print(f"{name}  " + "  ".join(f"{k} {fmt(v)}" for k, v in row.items()))
            return 0
        print(fmt(measure(argv[0], argv[1])))
        return 0
    except Refused as e:
        print(f"fly_metrics: {e}")
        return 2


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main(sys.argv[1:]))
