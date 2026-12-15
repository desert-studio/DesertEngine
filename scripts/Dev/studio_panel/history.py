#!/usr/bin/env python3
"""studio_panel.history - what a code's finished scenario runs measured, as a row per run (STUDIO-PANEL D13, D14, D17).

Read only, from what the tools write today (one parser per fact, never a second one):
  - result.txt (play_scenario.py): the verdict line, `FAIL порог <frame> <metric> got <x> need <op> <n>` per threshold
    that did not hold, `gpu <System> <ms>` per system of a Мерило run's closing profile-dump;
  - scenario.scn (the run's copy): the `Порог` lines - the scenario's own thresholds, drawn as the series' limits;
  - editor.log: the last `profile-dump` through scripts/Dev/frames_metric.py (dump_lines, FRAME_LEVEL, its per-pass
    table), the memory budget line and `[Startup] phase <name>: N item(s) in X s (expected Y s)`;
  - <frame>.boot.txt: key=value of the loading measure.
A finished run is immutable: its row is cached in limits.PANEL_HOME/cache/<CODE>.json keyed by result.txt's
(mtime, size) - a run is parsed once.

A point is red when its run's result.txt has a `FAIL порог` line for that metric: the label is that line's got / need
(the reference the acceptance names). Metric keys are the `Порог` words: `profile:gpu-system:<System>`,
`profile:<frame-level key>`, `profile:<column>:<scope>` of the per-pass table, `boot:<frame>:<key>`,
`startup:<phase>` (seconds).

Also the instrument files of the debug and machine views: Nsight captures and passdiff files (header and `first:`
line), knock-out runs (<CODE>-KO*) beside their base, PresentMon csv files (frame ms p50 / p99 per file).
"""
import json
import os
import re
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import api  # noqa: E402  the contract (REPO, limits on the path, the scenario keywords)
from api import limits, scn_words  # noqa: E402

sys.path.insert(0, os.path.join(api.REPO, "scripts", "Dev"))
import frames_metric  # noqa: E402  the profile-dump parser play_scenario's thresholds use

CACHE_DIR = limits.PANEL_HOME + "/cache"
CACHE_VERSION = 1           # the cache is derived data: another version is rebuilt from the runs, never migrated
RUN_PREFIX = "scn-"         # play_scenario.py: <SCRATCH>/<CODE>/frames/scn-MMDD-HHMMSS
LATEST = "scn-latest"       # ... and its pointer: a symlink, or scn-latest.txt naming the folder
PASSES_KEPT = 40            # per-pass rows kept per run: the heaviest by max(gpu ms, cpu ms) of the closing dump
PASS_COLUMNS = ("gpu-ms", "cpu-ms")  # the per-pass table's columns kept as series (frames_metric's dashed names)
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


def _dump_values(run_dir):
    """{metric: value} of the run's closing profile-dump (the last one in editor.log), {} without a dump."""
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
    header = next((i for i, l in enumerate(lines) if l.split()[:1] == ["scope"]), None)
    if header is not None:
        columns = [c.replace(" ", "-") for c in re.split(r"\s{2,}", lines[header].strip())[1:]]
        keep = [c for c in PASS_COLUMNS if c in columns]
        rows = []
        for line in lines[header + 1:]:
            words = line.split()
            if len(words) <= len(columns):
                continue
            scope = " ".join(words[:-len(columns)])
            try:
                cells = {c: float(words[len(words) - len(columns) + columns.index(c)]) for c in keep}
            except ValueError:
                continue
            rows.append((max(cells.values(), default=0.0), scope, cells))
        for _, scope, cells in sorted(rows, key=lambda r: -r[0])[:PASSES_KEPT]:
            for c, v in cells.items():
                values[f"profile:{c}:{scope}"] = v
    return values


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
    values = _dump_values(run_dir)
    for system, ms in res["gpu"].items():  # result.txt's closing-dump lines: the number play_scenario printed
        values[f"profile:gpu-system:{system}"] = ms
    boot, boot_text = boot_values(run_dir)
    values.update(boot)
    startup = _startup(run_dir)
    for s in startup:
        values[f"startup:{s['phase']}"] = s["s"]
    return {"dir": run_dir, "t": os.path.getmtime(f"{run_dir}/result.txt"), "verdict": res["verdict"],
            "result": res["result"], "fails": res["fails"], "thresholds": thresholds_of(scenario_lines(run_dir)),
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
            limits_of.setdefault(th["metric"], [])
            if th not in limits_of[th["metric"]]:
                limits_of[th["metric"]].append(th)
        fails = {}
        for fl in row["fails"]:
            fails.setdefault(fl["metric"], fl)
        for metric in sorted(set(row["values"]) | set(fails)):
            fl = fails.get(metric)
            series.setdefault(metric, []).append({
                "dir": row["dir"], "t": row["t"], "v": row["values"].get(metric), "red": fl is not None,
                "got": fl["got"] if fl else "", "op": fl["op"] if fl else "", "need": fl["need"] if fl else "",
                "frame": fl["frame"] if fl else ""})
    runs = [{k: r[k] for k in ("dir", "t", "verdict", "result", "fails", "boot", "startup")} for r in rows]
    return {"code": code, "runs": runs, "series": series, "limits": limits_of}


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
