#!/usr/bin/env python3
"""studio_panel.history - what a code's finished scenario runs measured, as a row per run (STUDIO-PANEL D13, D14, D17).

Read only, from what the tools write today (one parser per fact, never a second one):
  - result.txt (play_scenario.py): the verdict line, `FAIL порог <frame> <metric> got <x> need <op> <n>` per threshold
    that did not hold, `gpu <System> <ms>` per system of a Мерило run's closing profile-dump;
  - scenario.scn (the run's copy): the `Порог` lines - the scenario's own thresholds, drawn as the series' limits;
  - editor.log through scripts/Dev/frames_metric.py: a `Порог` profile metric by profile_metric at the dump
    play_scenario measured it at (the line_NNN_profile-dump.txt replies before its frame), the closing dump's systems
    (gpu_systems) and FRAME_LEVEL values, the memory budget line, `[Startup] phase <name>: N item(s) in X s (expected
    Y s)`;
  - <frame>.boot.txt: key=value of the loading measure.
A finished run is immutable: its row is cached in limits.PANEL_HOME/cache/<CODE>.json keyed by result.txt's
(mtime, size) - a run is parsed once.

Series keys: a threshold is `<metric>@<frame>` (its `Порог` words; one metric may be gated at several frames, each at
its own dump), red when the run's result.txt has its `FAIL порог` line - the label is that line's got / need, the value
profile_metric's own number. The closing dump gives `profile:gpu-system:<System>` and `profile:<frame-level key>`;
then `boot:<frame>:<key>` and `startup:<phase>` (seconds). Per-pass cells are series only where a `Порог` names them
(frames_metric has no table reader to share; see the package report).

Also the instrument files of the debug and machine views: Nsight captures and passdiff files (header and `first:`
line), knock-out runs (<CODE>-KO*) beside their base, PresentMon csv files (frame ms p50 / p99 per file).

And the ETA of a running ratchet (STUDIO-PANEL-UX D8): the median length of each scenario over the ratchet files
studio.py writes (limits.STUDIO_HOME/ratchet-<head>.txt), a scenario never ratcheted before at the median of the items
this ratchet already ended. Rows of a hung step (HANG) or a pass cut by a sleep (СОН) say nothing about a length.
"""
import glob
import json
import os
import re
import statistics
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import api  # noqa: E402  the contract (REPO, limits on the path, the scenario keywords)
from api import limits, scn_words  # noqa: E402

sys.path.insert(0, os.path.join(api.REPO, "scripts", "Dev"))
import frames_metric  # noqa: E402  the profile-dump parser play_scenario's thresholds use

CACHE_DIR = limits.PANEL_HOME + "/cache"
CACHE_VERSION = 2           # the cache is derived data: another version is rebuilt from the runs, never migrated
RUN_PREFIX = "scn-"         # play_scenario.py: <SCRATCH>/<CODE>/frames/scn-MMDD-HHMMSS
LATEST = "scn-latest"       # ... and its pointer: a symlink, or scn-latest.txt naming the folder
PROFILE_PREFIX = "profile:"  # a threshold metric frames_metric.profile_metric answers (play_scenario's `Порог`)
AT = "@"                     # a threshold's series key: <metric>@<frame>
DUMP_REPLY = re.compile(r"^line_(\d+)_profile-dump\.txt$")  # play_scenario keeps each answered dump step's reply
KO_MARK = "-KO"             # a knock-out scenario is the base code + -KO[...] (GRASS-T0-KO2, SMEAR-KO-CSM)
CAPTURE_SUFFIX = ".ngfx-capture"
PASSDIFF_PREFIX = "passdiff"
PRESENTMON_FRAME_COLUMNS = ("msbetweenpresents", "frametime")  # PresentMon 1.x / 2.x, the frame-to-frame interval

FAIL_LINE = re.compile(r"^FAIL порог (\S+) (.+?) got (.+) need (<=|>=|==|!=|<|>) (\S+)\s*$")
GPU_LINE = re.compile(r"^gpu (\S+) ([0-9.]+)\s*$")
BUDGET = re.compile(r"device-local ([0-9.]+) MB of a ([0-9.]+) MB budget")
RUN_PEAK = re.compile(r"run peak ([0-9.]+) MB")
STARTUP = re.compile(r"\[Startup\] phase (.+?): (\d+) item\(s\) in ([0-9.]+) s \(expected ([0-9.]+) s\)")


def frames_dir(code):
    return f"{limits.SCRATCH}/{code}/frames".replace("\\", "/")


def norm(path):
    return os.path.normpath(path).replace("\\", "/")


def latest_run(code):
    """The run folder scn-latest points at, or "" (never played)."""
    base = frames_dir(code)
    link = f"{base}/{LATEST}"
    if os.path.islink(link):
        return norm(os.path.realpath(link))
    try:
        with open(link + ".txt", encoding="utf-8") as f:
            return norm(f.read().strip())
    except OSError:
        return ""


def runs_of(code):
    """Every run folder of a code, oldest first (by the folder's mtime: names carry no year)."""
    base = frames_dir(code)
    try:
        names = [n for n in os.listdir(base) if n.startswith(RUN_PREFIX) and n != LATEST and not n.endswith(".txt")]
    except OSError:
        return []
    dirs = []
    for n in names:
        try:
            dirs.append((os.path.getmtime(f"{base}/{n}"), f"{base}/{n}"))
        except OSError:
            continue
    return [d for _, d in sorted(dirs)]


def result_of(run_dir):
    """{"verdict", "result", "fails": [{frame, metric, got, op, need}], "gpu": {System: ms}} of result.txt, or None."""
    try:
        with open(f"{run_dir}/result.txt", encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    except OSError:
        return None
    first = lines[0].strip() if lines else ""
    word = first.split(" ")[0] if first else ""
    out = {"verdict": word if word in ("PASS", "FAIL") else "", "result": first, "fails": [], "gpu": {}}
    for line in lines[1:]:
        m = FAIL_LINE.match(line)
        if m:
            out["fails"].append({"frame": m.group(1), "metric": m.group(2), "got": m.group(3), "op": m.group(4),
                                 "need": m.group(5)})
            continue
        m = GPU_LINE.match(line)
        if m:
            out["gpu"][m.group(1)] = float(m.group(2))
    return out


def scenario_lines(run_dir):
    try:
        with open(f"{run_dir}/scenario.scn", encoding="utf-8", errors="replace") as f:
            return f.read().splitlines()
    except OSError:
        return []


def thresholds_of(lines):
    """The `Порог <frame> <metric> <op> <number>` lines of a scenario: [{frame, metric, op, need}]."""
    out = []
    for line in lines:
        words = line.strip().split()
        if len(words) >= 5 and words[0].lower() in scn_words.THRESHOLD:
            out.append({"frame": words[1], "metric": " ".join(words[2:-2]), "op": words[-2], "need": words[-1]})
    return out


def then_lines(lines):
    """{frame: what the `Тогда` line says it must show} in scenario order."""
    out = {}
    for line in lines:
        words = line.strip().split(maxsplit=2)
        if len(words) >= 2 and words[0].lower() in scn_words.THEN:
            out[words[1]] = words[2] if len(words) > 2 else ""
    return out


def _dump_at(run_dir, frames):
    """{frame: the profile-dump steps answered before it was shot} - play_scenario's dump_at, rebuilt from the run
    folder: scenario.scn is its verbatim copy (line numbers hold) and line_NNN_profile-dump.txt marks each answered
    dump step."""
    try:
        answered = sorted(int(m.group(1)) for m in map(DUMP_REPLY.match, os.listdir(run_dir)) if m)
    except OSError:
        return {}
    shot_at = {}
    for n, raw in enumerate(scenario_lines(run_dir), 1):
        words = raw.strip().split(maxsplit=2)
        if len(words) >= 2 and words[0].lower() in scn_words.THEN and words[1] in frames:
            shot_at[words[1]] = n  # a frame named twice is read at its last shot, as play_scenario's dump_at is
    return {frame: sum(1 for a in answered if a < n) for frame, n in shot_at.items()}


def _dump_values(run_dir, thresholds):
    """{metric: value} of a finished run. A threshold's profile metric is frames_metric.profile_metric at the dump
    play_scenario measured it at, so a red point stands at its own got/need; the rest is read from the closing dump
    (the last in editor.log) through frames_metric's own tables. {} without a dump."""
    log = f"{run_dir}/editor.log"
    dumps = 0
    try:
        with open(log, encoding="utf-8", errors="replace") as f:
            for line in f:
                dumps += frames_metric.DUMP_BEGIN in line
    except OSError:
        return {}
    if not dumps:
        return {}
    values = {}
    try:
        lines = frames_metric.dump_lines(run_dir, dumps)
        systems = frames_metric.gpu_systems(log, dumps)
    except frames_metric.Refused:
        return {}
    for system, ms in systems.items():
        values[f"profile:gpu-system:{system}"] = ms
    for key, rx in frames_metric.FRAME_LEVEL.items():
        for line in lines:
            m = rx.search(line)
            if m:
                values[f"profile:{key}"] = float(m.group(1))
                break
    for line in lines:
        m = BUDGET.search(line)
        if m:
            values["profile:device-local-budget-mb"] = float(m.group(2))
        m = RUN_PEAK.search(line)
        if m:
            values["profile:run-peak-mb"] = float(m.group(1))
    measured = [th for th in thresholds if th["metric"].startswith(PROFILE_PREFIX)]
    dump_at = _dump_at(run_dir, {th["frame"] for th in measured})
    for th in measured:
        if th["frame"] not in dump_at:
            continue  # the run failed before this frame was shot: play_scenario measured nothing either
        try:
            values[threshold_key(th)] = frames_metric.profile_metric(run_dir, th["metric"][len(PROFILE_PREFIX):],
                                                                     dump_at[th["frame"]])
        except frames_metric.Refused:
            continue  # refused at its dump: no value, result.txt's `FAIL порог ... got n/a (<why>)` is the point
    return values


def threshold_key(th):
    """The series key of a `Порог` line or of its `FAIL порог` line: both carry frame and metric."""
    return f"{th['metric']}{AT}{th['frame']}"


def boot_values(run_dir):
    """{boot:<frame>:<key>: number} of every <frame>.boot.txt, and {frame: {key: text}} of the non-numbers."""
    values, text = {}, {}
    try:
        names = [n for n in os.listdir(run_dir) if n.endswith(".boot.txt")]
    except OSError:
        return values, text
    for n in names:
        frame = n[:-len(".boot.txt")]
        try:
            with open(f"{run_dir}/{n}", encoding="utf-8", errors="replace") as f:
                for line in f:
                    key, sep, val = line.strip().partition("=")
                    if not sep:
                        continue
                    try:
                        values[f"boot:{frame}:{key}"] = float(val)
                    except ValueError:
                        text.setdefault(frame, {})[key] = val
        except OSError:
            continue
    return values, text


def _startup(run_dir):
    out = []
    try:
        with open(f"{run_dir}/editor.log", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = STARTUP.search(line)
                if m:
                    out.append({"phase": m.group(1), "items": int(m.group(2)), "s": float(m.group(3)),
                                "expected": float(m.group(4))})
    except OSError:
        pass
    return out


def run_row(run_dir):
    """The row of one finished run (result.txt exists), or None while it runs."""
    res = result_of(run_dir)
    if res is None:
        return None
    thresholds = thresholds_of(scenario_lines(run_dir))
    values = _dump_values(run_dir, thresholds)
    for system, ms in res["gpu"].items():  # result.txt's closing-dump lines: the number play_scenario printed
        values[f"profile:gpu-system:{system}"] = ms
    boot, boot_text = boot_values(run_dir)
    values.update(boot)
    startup = _startup(run_dir)
    for s in startup:
        values[f"startup:{s['phase']}"] = s["s"]
    return {"dir": run_dir, "t": os.path.getmtime(f"{run_dir}/result.txt"), "verdict": res["verdict"],
            "result": res["result"], "fails": res["fails"], "thresholds": thresholds,
            "values": values, "boot": boot_text, "startup": startup}


def _key(run_dir):
    st = os.stat(f"{run_dir}/result.txt")
    return [st.st_mtime, st.st_size]


def _cache_path(code):
    return f"{CACHE_DIR}/{code}.json"


def rows_of(code):
    """The rows of every finished run of a code, oldest first; parses only the runs the cache does not hold."""
    try:
        with open(_cache_path(code), encoding="utf-8") as f:
            cache = json.load(f)
        if cache.get("v") != CACHE_VERSION:
            cache = {"v": CACHE_VERSION, "runs": {}}
    except (OSError, ValueError):
        cache = {"v": CACHE_VERSION, "runs": {}}
    rows, changed, alive = [], False, set()
    for run_dir in runs_of(code):
        try:
            key = _key(run_dir)
        except OSError:
            continue  # still running: no result.txt yet
        alive.add(run_dir)
        hit = cache["runs"].get(run_dir)
        if hit and hit["key"] == key:
            rows.append(hit["row"])
            continue
        row = run_row(run_dir)
        if row is None:
            continue
        cache["runs"][run_dir] = {"key": key, "row": row}
        rows.append(row)
        changed = True
    for gone in [d for d in cache["runs"] if d not in alive]:  # a run folder deleted by hand leaves the cache too
        del cache["runs"][gone]
        changed = True
    if changed:
        os.makedirs(CACHE_DIR, exist_ok=True)
        tmp = f"{_cache_path(code)}.{os.getpid()}.{threading.get_ident()}.tmp"  # two page threads may parse one code
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(cache, f, ensure_ascii=False)
        os.replace(tmp, _cache_path(code))
    return sorted(rows, key=lambda r: r["t"])


def profile(code):
    """The `profile` view of one code: runs, and per metric a series over the runs with its red points and limits."""
    if not code:
        return {"refused": "profile needs ?code=<scenario code>"}
    if not os.path.isdir(frames_dir(code)):
        return {"refused": f"{code} was never played ({frames_dir(code)} does not exist)"}
    rows = rows_of(code)
    series, limits_of = {}, {}
    for row in rows:
        for th in row["thresholds"]:
            limits_of.setdefault(threshold_key(th), [])
            if th not in limits_of[threshold_key(th)]:
                limits_of[threshold_key(th)].append(th)
        fails = {}
        for fl in row["fails"]:
            fails.setdefault(threshold_key(fl), fl)
        for metric in sorted(set(row["values"]) | set(fails)):
            fl = fails.get(metric)
            series.setdefault(metric, []).append({
                "dir": row["dir"], "t": row["t"], "v": row["values"].get(metric), "red": fl is not None,
                "got": fl["got"] if fl else "", "op": fl["op"] if fl else "", "need": fl["need"] if fl else "",
                "frame": fl["frame"] if fl else ""})
    runs = [{k: r[k] for k in ("dir", "t", "verdict", "result", "fails", "boot", "startup")} for r in rows]
    return {"code": code, "runs": runs, "series": [_series(m, pts) for m, pts in sorted(series.items())],
            "limits": limits_of}


def _series(metric, points):
    """One chart line in the page's shape {name, frame, kind, unit, points: [{run, t, v, red, got, need}]}: kind `gpu` is a
    profile:gpu-system:<System> line; a red point without a value is drawn at its `got`."""
    metric, _, frame = metric.partition(AT)
    kind, _, name = metric.partition(":")
    if metric.startswith("profile:gpu-system:"):
        kind, name = "gpu", metric.rsplit(":", 1)[1]
    elif kind == "profile":
        kind = "memory" if name.endswith("-mb") else "frame" if name.endswith("-ms") else "profile"
    unit = "ms" if kind == "gpu" or name.endswith("-ms") else "MB" if name.endswith("-mb") else ""
    pts = []
    for p in points:
        v = p["v"]
        if v is None and p["red"]:
            try:
                v = float(p["got"])
            except (TypeError, ValueError):
                v = None
        if v is not None:
            pts.append({"run": p["dir"], "t": p["t"], "v": v, "red": p["red"], "got": p["got"], "need": p["need"]})
    return {"name": name, "frame": frame, "kind": kind, "unit": unit, "points": pts}


# ---- the debug view's instrument files ------------------------------------------------------------------------------
def passdiff_summary(path):
    """{"path", "header", "first", "t"} of a passdiff file: its `# passdiff ...` header and its `first:` line."""
    header, first = "", ""
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                if not header and line.startswith("# "):
                    header = line[2:].strip()
                if line.startswith("first:"):
                    first = line.strip()
                    break
        t = os.path.getmtime(path)
    except OSError as e:
        return {"path": norm(path), "header": "", "first": "", "t": 0, "refused": str(e)}
    return {"path": norm(path), "header": header, "first": first, "t": t}


def capture_summary(path):
    try:
        st = os.stat(path)
    except OSError as e:
        return {"path": norm(path), "mb": 0, "t": 0, "refused": str(e)}
    return {"path": norm(path), "mb": round(st.st_size / 2 ** 20, 1), "t": st.st_mtime}


def instruments_in(run_dir):
    """The captures and passdiff files a run folder holds."""
    try:
        names = os.listdir(run_dir)
    except OSError:
        return [], []
    caps = [capture_summary(f"{run_dir}/{n}") for n in names if n.endswith(CAPTURE_SUFFIX)]
    diffs = [passdiff_summary(f"{run_dir}/{n}") for n in names if n.startswith(PASSDIFF_PREFIX) and n.endswith(".txt")]
    return caps, diffs


def base_code(code):
    return code.split(KO_MARK)[0] if KO_MARK in code else code


def debug(code, elsewhere):
    """The `debug` view: captures and passdiff files of the code's runs and of its variants (<base>-*), the ones found
    under limits.AFTMP (`elsewhere`: {"captures": [path], "passdiffs": [path]} from the readers' sweep), and the
    knock-out codes' last runs beside the base's last run."""
    out = {"code": code, "captures": [], "passdiffs": [], "knockouts": [], "base": None,
           "aftmp": {"captures": [capture_summary(p) for p in elsewhere.get("captures", [])],
                     "passdiffs": [passdiff_summary(p) for p in elsewhere.get("passdiffs", [])]}}
    if not code:
        return out
    base = base_code(code)
    try:
        codes = sorted(n for n in os.listdir(limits.SCRATCH) if n == base or n.startswith(base + "-"))
    except OSError as e:
        return {"refused": f"{limits.SCRATCH}: {e}"}
    for c in codes:
        for run_dir in runs_of(c):
            caps, diffs = instruments_in(run_dir)
            out["captures"] += [dict(x, code=c, run=run_dir) for x in caps]
            out["passdiffs"] += [dict(x, code=c, run=run_dir) for x in diffs]
        last = latest_run(c)
        res = result_of(last) if last else None
        entry = {"code": c, "dir": last, "verdict": res["verdict"] if res else "", "result": res["result"] if res else "",
                 "fails": res["fails"] if res else []}
        if c == base:
            out["base"] = entry
        elif c.startswith(base + KO_MARK):
            out["knockouts"].append(entry)
    out["captures"].sort(key=lambda x: -x["t"])
    out["passdiffs"].sort(key=lambda x: -x["t"])
    return out


# ---- PresentMon -----------------------------------------------------------------------------------------------------
def presentmon_columns(path):
    """The frame-interval column index of a PresentMon csv (its header), or -1 when the file is not one."""
    try:
        with open(path, encoding="utf-8-sig", errors="replace") as f:
            head = [c.strip().lower() for c in f.readline().split(",")]
    except OSError:
        return -1
    if "application" not in head:
        return -1
    return next((head.index(c) for c in PRESENTMON_FRAME_COLUMNS if c in head), -1)


def presentmon_summary(path):
    """{"path", "t", "frames", "p50", "p99", "max", "app"} - frame ms of a PresentMon csv; "refused" when unreadable."""
    col = presentmon_columns(path)
    if col < 0:
        return {"path": norm(path), "refused": "no PresentMon header (Application, msBetweenPresents / FrameTime)"}
    ms, apps = [], {}
    try:
        with open(path, encoding="utf-8-sig", errors="replace") as f:
            f.readline()
            for line in f:
                cells = line.split(",")
                if len(cells) <= col:
                    continue
                try:
                    ms.append(float(cells[col]))
                except ValueError:
                    continue
                apps[cells[0]] = apps.get(cells[0], 0) + 1
        t = os.path.getmtime(path)
    except OSError as e:
        return {"path": norm(path), "refused": str(e)}
    if not ms:
        return {"path": norm(path), "refused": "no frame rows"}
    ms.sort()
    pick = lambda q: round(ms[min(len(ms) - 1, int(q * len(ms)))], 3)
    return {"path": norm(path), "t": t, "frames": len(ms), "p50": pick(0.50), "p99": pick(0.99), "max": round(ms[-1], 3),
            "app": max(apps, key=apps.get) if apps else ""}


# ---- the ETA of a ratchet (STUDIO-PANEL-UX D8) ----------------------------------------------------------------------
RATCHET_FILES = "ratchet-*.txt"   # studio.py ratchet_path: limits.STUDIO_HOME/ratchet-<head>.txt
RATCHET_MINUTES = re.compile(r"^([0-9.]+) мин$")  # its row: scenario<TAB>N.N мин<TAB>verdict (studio.py cmd_ratchet)
SLEEP_MARK = "СОН"   # studio.py ratchet: the verdict of a pass the PC slept through (the scenario is played again)
HANG_MARK = "HANG"   # play_scenario.py: a step that did not answer - the row's length is the deadline, not the scenario
_ratchet_cache = {}  # ratchet file -> ((mtime, size), {scenario key: [seconds]}); an unchanged file is parsed once


def scenario_key(path):
    """A scenario as both the ratchet rows (tree-relative) and the progress record items name it: from Scenarios/ on."""
    path = (path or "").replace("\\", "/")
    at = path.find("Scenarios/")
    return path[at:] if at >= 0 else path


def cut_by_sleep(verdict):
    """The pass of a ratchet item the PC slept through: neither a red nor an ended item (it is played again)."""
    return (verdict or "").startswith(SLEEP_MARK)


def _says_length(verdict):
    return not cut_by_sleep(verdict) and HANG_MARK not in (verdict or "")


def _ratchet_seconds(path):
    """{scenario key: [seconds]} of one ratchet file's rows whose verdict says how long the scenario takes."""
    out = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            cells = line.rstrip("\r\n").split("\t")
            if len(cells) < 3 or not cells[0].endswith(".scn"):
                continue  # the head line, a ДОЛГО line
            m = RATCHET_MINUTES.match(cells[1].strip())
            if m and _says_length(cells[2]):
                out.setdefault(scenario_key(cells[0]), []).append(float(m.group(1)) * 60)
    return out


def ratchet_history():
    """{scenario key: [seconds]} over every ratchet file; a file is re-read only when its (mtime, size) moved (studio.py
    appends a row after each item)."""
    paths = {norm(p) for p in glob.glob(f"{limits.STUDIO_HOME}/{RATCHET_FILES}")}
    for gone in [p for p in _ratchet_cache if p not in paths]:
        del _ratchet_cache[gone]
    out = {}
    for path in sorted(paths):
        try:
            st = os.stat(path)
            key = (st.st_mtime, st.st_size)
            hit = _ratchet_cache.get(path)
            if not hit or hit[0] != key:
                hit = (key, _ratchet_seconds(path))
                _ratchet_cache[path] = hit
        except OSError:
            continue  # deleted between the glob and the read
        for scn, secs in hit[1].items():
            out.setdefault(scn, []).extend(secs)
    return out


def ratchet_eta(items, item, item_elapsed_s, done):
    """Seconds to the end of a ratchet: per item not ended yet, the median of its past rows, else the median of this
    ratchet's ended items; the running item counts what is left of its median. -1 when an item has neither (a scenario
    never ratcheted, before the first item of this ratchet ended) or there is no plan. items: the record's plan; item:
    the running one or ""; done: the record's [{"item", "verdict", "s"}] (s = awake seconds)."""
    if not items:
        return -1.0
    lengths = [d["s"] for d in done if _says_length(d["verdict"])]
    own = statistics.median(lengths) if lengths else None
    ended = {scenario_key(d["item"]) for d in done if not cut_by_sleep(d["verdict"])}
    past = ratchet_history()
    running = scenario_key(item)
    total = 0.0
    for key in (scenario_key(i) for i in items):
        if key in ended:
            continue
        est = statistics.median(past[key]) if past.get(key) else own
        if est is None:
            return -1.0
        total += max(0.0, est - item_elapsed_s) if key == running else est
    return total
