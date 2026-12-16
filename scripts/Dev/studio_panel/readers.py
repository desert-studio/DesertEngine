#!/usr/bin/env python3
"""studio_panel.readers - every view of the studio panel, read from the files the tools already write (STUDIO-PANEL
package B; the protocol is api.Readers, the server calls only snapshot / view / poll / file_allowed / note_job).

Read only: each file keeps its one writer (play_scenario, build_land / build_gate, studio / pipeline, the retired agent_guard,
notion_board, Windows). The panel writes only under limits.PANEL_HOME: cache/<CODE>.json (history.py) and
cache/gpu_lock.jsonl (the GPU holder's history - nobody else records it, and a BSOD wipes the memory).

Views (api.VIEWS; JSON fields the page draws):
  now       {"gpu": {"holder": api.gpu_holder() | null, "runs": [RunNow]}, "builds": [BuildRow], "agents": [AgentRow],
             "disks": [Disk], "bsod": Bsod | null, "windows": [api.Window], "alerts": [str], "t"}
            RunNow {"code", "dir", "n", "m", "last", "verdict", "result", "steps", "shot"} (api.run_progress)
            BuildRow {"tree", "log", "why", "head", "t", "state", "phase", "n", "m", "errors", "rc", "minutes"}
            AgentRow {"id", "code", "type", "t0", "t1", "outcome", "calls", "last": Call | null, "report": path | ""}
            Call {"t", "tool", "decision", "note", "cmd"};  Disk {"drive", "free_gb", "total_gb", "low"}
            Bsod {"file", "t", "code", "job": {"id", "kind", "params", "state"} | null, "holder": {...} | null}
  feed      ?since=<epoch> (default: seen.json's "feed") -> {"since", "items": [{"t", "kind", "text", ...}], "unseen"}
            kind: event (events.csv) | job (a job ended) | deny (a guard refused) | report (an agent's final report)
  scenarios ?filter=<text> -> {"scenarios": [{"code", "path", "dir", "t", "verdict", "result", "fails", "prev",
            "regressed", "frames"}]} regressed (FAIL after PASS) first, then FAIL, newest first
  run       ?dir=<run folder> -> {"dir", "code", "progress", "frames": [{"name", "path", "then", "ref"}], "index",
            "result", "log_tail", "boot", "captures", "passdiffs"}
  pipeline  ?code=<feature or package> -> {"stages", "features": [...], "topics": [...], "tries_max"}
  agents    ?id=<agent id> -> {"live": [AgentRow], "recent": [AgentRow]} | {"agent": AgentRow + "text" (reports/<id>.md,
            else the transcript's last answer: D11, a report of any length), "text_from", "transcript", "calls_list"}
  board     ?status=<status> -> {"counts": {status: n}, "cards": [...], "queue": {"queued", "oldest_h", ...}}
  build     ?log=<log path> -> {"builds": [BuildRow]} | {"build": BuildRow + "tail": str}
  debug     ?code=<CODE> -> history.debug
  profile   ?code=<CODE> -> history.profile | {"codes": [codes whose scenario has a Мерило line]}
  machine   -> {"disks", "bsods", "gpu_lock", "scratch": [{"code", "gb"}], "presentmon": [...], "sweep"}

Events (poll): gpu {holder}; run RunNow + {"state": "running" | "ended" | "stopped"}; frame {"code", "dir", "frame",
"path"}; build BuildRow; agent {"id", "code", "type", "last"}; deny Call + {"agent", "type"}; pipeline {"stages":
{stage: n}}; report {"id", "code", "type", "outcome", "report"}; feed {"t", "event", "code", "agent", "tags"}; board
{"counts"}; disk Disk; window api.Window (appeared or gone: "gone": true); bsod Bsod; profile {"code", "dir"}.
"""
import calendar
import collections
import csv
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import api  # noqa: E402
import history  # noqa: E402
import winwatch  # noqa: E402
from api import limits  # noqa: E402
import build_gate  # noqa: E402  (.claude/tools, put on the path by api) the ledger and a build's state, its own rule
import pipeline  # noqa: E402  the stage chain and the topic outcomes have one home

REPORTS = limits.STUDIO_HOME + "/reports"          # the retired agent_guard.py: <agent id>.md, only for a report over the limit
TRANSCRIPTS = os.path.expanduser("~/.claude/projects").replace("\\", "/")  # <project>/<session>/subagents/agent-<id>.jsonl
SEEN = limits.PANEL_HOME + "/seen.json"            # the server writes it on /api/seen: {"report": [keys], "feed": t}
LOCK_HISTORY = limits.PANEL_HOME + "/cache/gpu_lock.jsonl"
LOCK_HISTORY_KEPT = 1000     # lines of the GPU holder history kept at start
MACHINE_EVERY_S = 10         # the dumps folder is looked at this often (design: BSOD once per 10 s by its mtime)
SWEEP_EVERY_S = 600          # a full crawl of SCRATCH and AFTMP (sizes, captures, PresentMon) starts this often
SWEEP_BUDGET_S = 0.01        # ... spending at most this per watcher tick (12-15: AFTMP alone is a 4 s walk)
GUARD_START_BYTES = 1 << 20  # at start: the agents' last calls come from this much of log.jsonl's tail
DENIES_KEPT = 500
CALLS_KEPT = 30              # tool calls kept per agent for the agents view
BUILD_TAIL_BYTES = 64 << 10  # a build log is read from this far before its end (ninja's counter is on every line)
BUILD_ROWS = 20              # ledger rows the build view lists
RECENT_AGENTS = 20
FEED_MAX = 300
FEED_DEFAULT_S = 24 * 3600   # the feed's window when seen.json has no "feed" time yet (the owner never marked it)
TRANSCRIPT_TAIL_BYTES = 512 << 10
LOG_TAIL_BYTES = 8 << 10     # the run view's editor.log tail
BSOD_EVENTS = 20             # System event 1001 records read per check
JOBS_KEPT = limits.PANEL_JOBS_KEEP
DRIVE_FIXED = 3


def _now():
    return time.time()


def _event(topic, data):
    return {"topic": topic, "t": _now(), "data": data}


def _norm(path):
    return os.path.normpath(path).replace("\\", "/") if path else ""


def _mtime(path):
    try:
        st = os.stat(path)
        return (st.st_mtime, st.st_size)
    except OSError:
        return None


def _read_json(path, empty):
    try:
        with open(path, encoding="utf-8") as f:
            return json.load(f), ""
    except FileNotFoundError:
        return empty, ""
    except (OSError, ValueError) as e:
        return empty, f"{path}: {e}"


def _tail(path, size):
    try:
        with open(path, "rb") as f:
            f.seek(0, 2)
            end = f.tell()
            f.seek(max(0, end - size))
            return f.read().decode("utf-8", errors="replace")
    except OSError:
        return ""


# ---- disks ----------------------------------------------------------------------------------------------------------
def disks():
    """Every fixed drive (Windows) or the volumes of the studio's roots elsewhere, red under limits.MIN_FREE_DISK_GB."""
    roots = []
    if os.name == "nt":
        import ctypes
        buf = ctypes.create_unicode_buffer(512)
        n = ctypes.windll.kernel32.GetLogicalDriveStringsW(len(buf), buf)
        roots = [d for d in buf[:n].split("\0") if d and ctypes.windll.kernel32.GetDriveTypeW(d) == DRIVE_FIXED]
    else:
        seen = set()
        for path in (limits.SCRATCH, limits.WORKTREE_ROOT, limits.STUDIO_HOME, limits.AFTMP, "/"):
            try:
                dev = os.stat(path).st_dev
            except OSError:
                continue
            if dev not in seen:
                seen.add(dev)
                roots.append(path)
    out = []
    for root in roots:
        try:
            u = shutil.disk_usage(root)
        except OSError:
            continue
        free = u.free / 1e9
        out.append({"drive": root.rstrip("\\/") or root, "free_gb": round(free, 1), "total_gb": round(u.total / 1e9, 1),
                    "low": free < limits.MIN_FREE_DISK_GB})
    return out


# ---- the crawl of SCRATCH and AFTMP (sizes, captures, passdiff files, csv files) -----------------------------------
class _Sweep:
    """A walk resumed tick by tick within SWEEP_BUDGET_S: the index is swapped in whole when a pass completes."""

    def __init__(self):
        self.index = {"t": 0.0, "scratch": {}, "captures": [], "passdiffs": [], "csv": []}
        self.started = 0.0
        self.gen = None
        self.pending = None

    def _walk(self):
        for kind, root in (("scratch", limits.SCRATCH), ("aftmp", limits.AFTMP)):
            stack = [root]
            while stack:
                d = stack.pop()
                try:
                    entries = list(os.scandir(d))
                except OSError:
                    continue
                for e in entries:
                    try:
                        if e.is_dir(follow_symlinks=False):
                            stack.append(e.path)
                            continue
                        size = e.stat(follow_symlinks=False).st_size
                    except OSError:
                        continue
                    path = _norm(e.path)
                    if kind == "scratch":
                        code = os.path.relpath(path, limits.SCRATCH).replace("\\", "/").split("/")[0]
                        self.pending["scratch"][code] = self.pending["scratch"].get(code, 0) + size
                    else:
                        if e.name.endswith(history.CAPTURE_SUFFIX):
                            self.pending["captures"].append(path)
                        elif e.name.startswith(history.PASSDIFF_PREFIX) and e.name.endswith(".txt"):
                            self.pending["passdiffs"].append(path)
                    if e.name.lower().endswith(".csv"):
                        self.pending["csv"].append(path)
                yield

    def tick(self):
        now = _now()
        if self.gen is None:
            if now - self.started < SWEEP_EVERY_S and self.index["t"]:
                return
            self.started = now
            self.pending = {"t": 0.0, "scratch": {}, "captures": [], "passdiffs": [], "csv": []}
            self.gen = self._walk()
        deadline = time.perf_counter() + SWEEP_BUDGET_S
        while time.perf_counter() < deadline:
            try:
                next(self.gen)
            except StopIteration:
                self.pending["t"] = _now()
                self.index, self.gen, self.pending = self.pending, None, None
                return


# ---- the state the watcher keeps between ticks ----------------------------------------------------------------------
class _Watch:
    def __init__(self):
        self.lock = threading.Lock()
        self.started = False
        self.errors = {}            # reader step -> its last failure, shown as an alert (never silent)
        self.holder = None
        self.frames_dirs = {}       # code -> mtime of SCRATCH/<code>/frames
        self.active = {}            # run dir -> {"code", "shot": [frames]}
        self.ledger_key = None
        self.ledger = []
        self.builds = {}            # log -> BuildRow of the builds seen running
        self.build_keys = {}        # log -> (mtime, size) of the log at its last read
        self.guard_off = 0
        self.calls = collections.defaultdict(lambda: collections.deque(maxlen=CALLS_KEPT))
        self.denies = collections.deque(maxlen=DENIES_KEPT)
        self.pipeline_key = None
        self.pipeline = {}
        self.events_off = 0
        self.reports_key = None
        self.reports = {}           # agent id -> report mtime
        self.board_key = None
        self.board = {}
        self.disks = []
        self.windows = []
        self.windows_refused = ""
        self.dumps_key = None
        self.dumps_t = 0.0
        self.bsods = []
        self.jobs = collections.OrderedDict()  # job id -> the last Job note_job saw
        self.lock_history = collections.deque(maxlen=LOCK_HISTORY_KEPT)
        self.sweep = _Sweep()
        self.scenario_cache = {}    # code -> (frames dir mtime, latest mtime, entry)
        self.measure_cache = {}     # .scn path -> (mtime, has a Мерило line)
        self.presentmon = {}        # csv path -> ((mtime, size), summary | None when not a PresentMon file)


_W = _Watch()  # one watcher per server process: the protocol is module-level functions (api.Readers)


# ---- poll steps (each returns its events; a failing step is an alert, the others still run) ------------------------
def _step_gpu(w):
    holder = api.gpu_holder()
    if holder == w.holder:
        return []
    w.holder = holder
    row = {"t": _now(), "holder": holder, "runs": [d for d in w.active]}
    w.lock_history.append(row)
    os.makedirs(os.path.dirname(LOCK_HISTORY), exist_ok=True)
    with open(LOCK_HISTORY, "a", encoding="utf-8") as f:
        f.write(json.dumps(row, ensure_ascii=False) + "\n")
    return [_event("gpu", {"holder": holder})]


def _newest_run(frames):
    try:
        names = [n for n in os.listdir(frames) if n.startswith(history.RUN_PREFIX) and n != history.LATEST
                 and not n.endswith(".txt")]
    except OSError:
        return ""
    best = max(names, key=lambda n: os.path.getmtime(f"{frames}/{n}"), default="")
    return f"{frames}/{best}" if best else ""


def _lock_since(w):
    """The time play_scenario took limits.GPU_LOCK when its pid is alive, else None: only a run folder written after
    a live lock was taken is in flight (a stale lock after a BSOD, the owner's own editor or an old crashed run with
    no result.txt is not). play_scenario's own rule: the lock pid among the live processes (guard_shell)."""
    pid = (w.holder or {}).get("lock_pid", 0)
    if pid <= 0:
        return None
    from guard_shell import process_names  # api put .claude/tools on the path
    if pid not in process_names():
        return None
    try:
        return os.path.getmtime(limits.GPU_LOCK)
    except OSError:
        return None


def _step_runs(w):
    events = []
    try:
        codes = os.listdir(limits.SCRATCH)
    except OSError as e:
        raise RuntimeError(f"{limits.SCRATCH}: {e}")
    since, looked = None, False  # the lock is read once per tick, and only when a frames dir changed
    for code in codes:
        frames = history.frames_dir(code)
        key = _mtime(frames)
        if key is None:
            continue
        old = w.frames_dirs.get(code)
        w.frames_dirs[code] = key
        if old == key:
            continue
        run = _newest_run(frames)
        if not run or run in w.active or os.path.exists(f"{run}/result.txt"):
            continue
        if not looked:
            since, looked = _lock_since(w), True
        if since is not None and os.path.getmtime(run) >= since:
            w.active[run] = {"code": code, "shot": []}
    for run in list(w.active):
        info = w.active[run]
        prog = api.run_progress(run)
        for frame in prog["shot"]:
            if frame not in info["shot"]:
                events.append(_event("frame", {"code": info["code"], "dir": run, "frame": frame,
                                               "path": f"{run}/{frame}.png"}))
        changed = prog["shot"] != info["shot"]
        info["shot"] = prog["shot"]
        state = "running"
        if prog["verdict"] or os.path.exists(f"{run}/result.txt"):
            state = "ended"
        elif w.holder is None and w.started:
            state = "stopped"  # the GPU is free and no result.txt: the run died (a crash, a kill)
        if changed or state != "running":
            events.append(_event("run", dict(prog, code=info["code"], dir=run, state=state)))
        if state == "ended":
            events.append(_event("profile", {"code": info["code"], "dir": run}))
        if state != "running":
            del w.active[run]
    return events


def _build_text(log):
    """The head and the tail of a build log: `--- Configuring/Building` sit at its start, ninja's counter and the errors
    at its end (the whole log when it is short)."""
    try:
        size = os.path.getsize(log)
        with open(log, "rb") as f:
            if size <= 2 * BUILD_TAIL_BYTES:
                return f.read().decode("utf-8", errors="replace")
            head = f.read(BUILD_TAIL_BYTES)
            f.seek(size - BUILD_TAIL_BYTES)
            return (head + b"\n" + f.read()).decode("utf-8", errors="replace")
    except OSError:
        return ""


def _build_row(row, state):
    log = row.get("log", "")
    text = _build_text(log)
    info = api.parse_build_log(text)
    if state in ("ok", "failed") and info["rc"] is None:
        # build_land.sh writes the exit code into <log>.rc (build_gate.state_of reads it), not always a log line
        rc = _text(log + ".rc").strip()
        info["phase"], info["rc"] = "done", int(rc) if rc.lstrip("-").isdigit() else None
    end = _mtime(log)
    minutes = ((end[0] if end and state != "running" else _now()) - row.get("t", _now())) / 60
    return {"tree": row.get("tree", ""), "log": log, "why": row.get("why", "") or row.get("reason", ""),
            "head": row.get("head", "")[:12], "t": row.get("t", 0), "state": state, "phase": info["phase"],
            "n": info["n"], "m": info["m"], "errors": info["errors"], "rc": info["rc"], "minutes": round(minutes, 1)}


def _step_builds(w):
    events = []
    key = _mtime(limits.BUILD_LEDGER)
    if key != w.ledger_key:
        w.ledger_key, w.ledger = key, build_gate.ledger()
    for row in w.ledger[-6:]:
        log = row.get("log", "")
        state = build_gate.state_of(row)
        was = w.builds.get(log)
        if state != "running" and (was is None or was["state"] != "running"):
            continue
        lk = _mtime(log)
        if was is not None and was["state"] == state and lk == w.build_keys.get(log):
            continue
        w.build_keys[log] = lk
        built = _build_row(row, state)
        if was is None or (built["n"], built["m"], built["phase"], built["state"], len(built["errors"])) != \
                (was["n"], was["m"], was["phase"], was["state"], len(was["errors"])):
            events.append(_event("build", built))
        if state == "running":
            w.builds[log] = built
        else:
            w.builds.pop(log, None)
            w.build_keys.pop(log, None)
    return events


def _call_of(rec):
    return {"t": rec.get("t", 0), "tool": rec.get("tool", ""), "decision": rec.get("decision", ""),
            "note": rec.get("note", ""), "cmd": rec.get("cmd", "")}


def _step_guard(w):
    try:
        size = os.path.getsize(limits.GUARD_LOG)
    except OSError:
        return []
    if not w.started:
        # the denies of the whole log (a substring test before parsing), the calls of its tail
        with open(limits.GUARD_LOG, "rb") as f:
            data = f.read()
        tail_from = max(0, len(data) - GUARD_START_BYTES)
        for raw in data.splitlines():
            if b'"deny"' in raw:
                try:
                    rec = json.loads(raw)
                except ValueError:
                    continue
                w.denies.append(dict(_call_of(rec), agent=rec.get("agent", ""), type=rec.get("type", "")))
        for raw in data[tail_from:].splitlines()[1:]:
            try:
                rec = json.loads(raw)
            except ValueError:
                continue
            w.calls[rec.get("agent", "")].append(_call_of(rec))
        w.guard_off = len(data)
        return []
    if size < w.guard_off:
        w.guard_off = 0  # agent_guard rotated the log
    if size == w.guard_off:
        return []
    with open(limits.GUARD_LOG, "rb") as f:
        f.seek(w.guard_off)
        data = f.read()
    cut = data.rfind(b"\n") + 1  # a line being written stays for the next tick
    w.guard_off += cut
    events, touched = [], {}
    for raw in data[:cut].splitlines():
        try:
            rec = json.loads(raw)
        except ValueError:
            continue
        aid = rec.get("agent", "")
        call = _call_of(rec)
        w.calls[aid].append(call)
        touched[aid] = (rec.get("type", ""), call)
        if rec.get("decision") == "deny":
            deny = dict(call, agent=aid, type=rec.get("type", ""))
            w.denies.append(deny)
            events.append(_event("deny", deny))
    runs = w.pipeline.get("runs", {})
    for aid, (kind, call) in touched.items():
        events.append(_event("agent", {"id": aid, "code": runs.get(aid, {}).get("code", ""), "type": kind,
                                       "last": call}))
    return events


def _stage_counts(p):
    counts = collections.Counter(f.get("stage", "") for f in p.get("features", {}).values())
    return {s: counts.get(s, 0) for s in pipeline.STAGES}


def _step_pipeline(w):
    key = _mtime(limits.PIPELINE)
    if key == w.pipeline_key:
        return []
    p, err = _read_json(limits.PIPELINE, None)
    if p is None:
        if err:
            raise RuntimeError(err)
        return []
    old = w.pipeline.get("runs", {})
    w.pipeline_key, w.pipeline = key, p
    if not w.started:
        return []
    events = [_event("pipeline", {"stages": _stage_counts(p)})]
    for aid, run in p.get("runs", {}).items():
        before = old.get(aid)
        if before is None:
            events.append(_event("agent", {"id": aid, "code": run.get("code", ""), "type": run.get("type", ""),
                                           "last": None}))
        elif not before.get("t1") and run.get("t1"):
            events.append(_event("report", {"id": aid, "code": run.get("code", ""), "type": run.get("type", ""),
                                            "outcome": run.get("outcome", ""), "report": _report_path(aid)}))
    return events


def _step_events(w):
    try:
        size = os.path.getsize(limits.EVENTS)
    except OSError:
        return []
    if not w.started:
        w.events_off = size
        return []
    if size < w.events_off:
        w.events_off = 0
    if size == w.events_off:
        return []
    with open(limits.EVENTS, "rb") as f:
        f.seek(w.events_off)
        data = f.read()
    cut = data.rfind(b"\n") + 1
    w.events_off += cut
    events = []
    for row in csv.reader(data[:cut].decode("utf-8", errors="replace").splitlines()):
        if len(row) >= 4 and row[0].isdigit():
            events.append(_event("feed", {"t": int(row[0]), "event": row[1], "code": row[2], "agent": row[3],
                                          "tags": row[4] if len(row) > 4 else ""}))
    return events


def _step_reports(w):
    key = _mtime(REPORTS)
    if key == w.reports_key:
        return []
    w.reports_key = key
    found = {}
    for path in glob.glob(f"{REPORTS}/*.md"):
        found[os.path.splitext(os.path.basename(path))[0]] = os.path.getmtime(path)
    new = [aid for aid, t in found.items() if w.reports.get(aid) != t]
    first = not w.started
    w.reports = found
    if first:
        return []
    runs = w.pipeline.get("runs", {})
    return [_event("report", {"id": aid, "code": runs.get(aid, {}).get("code", ""),
                              "type": runs.get(aid, {}).get("type", ""), "outcome": runs.get(aid, {}).get("outcome", ""),
                              "report": _report_path(aid)}) for aid in new]


def _board_counts(b):
    return dict(collections.Counter(c.get("status", "") for c in b.get("board", {}).values()))


def _step_board(w):
    key = _mtime(limits.BOARD_STATE)
    if key == w.board_key:
        return []
    b, err = _read_json(limits.BOARD_STATE, None)
    if b is None:
        if err:
            raise RuntimeError(err)
        return []
    w.board_key, w.board = key, b
    return [_event("board", {"counts": _board_counts(b)})] if w.started else []


def _step_disks(w):
    now = disks()
    shape = lambda d: (int(d["free_gb"]), d["low"]) if d else None  # an event per whole GB, not per written frame
    old = {d["drive"]: d for d in w.disks}
    events = [_event("disk", d) for d in now if shape(d) != shape(old.get(d["drive"]))]
    w.disks = now
    return events if w.started else []


def _step_windows(w):
    """The windows the panel shows: the warnings, and the GPU programs' own (a run's editor, a game, Nsight)."""
    from guard_shell import GPU_PROGRAMS
    gpu = {p.lower() for p in GPU_PROGRAMS}
    found, refused = winwatch.scan()
    w.windows_refused = refused
    now = [x for x in found if x["dialog"] or x["process"].lower() in gpu]
    key = lambda x: (x["pid"], x["title"], x["cls"])
    old = {key(x): x for x in w.windows}
    new = {key(x): x for x in now}
    w.windows = now
    if not w.started:
        return []
    events = [_event("window", x) for k, x in new.items() if k not in old]
    events += [_event("window", dict(x, gone=True)) for k, x in old.items() if k not in new]
    return events


_EVENT = re.compile(r"<Event .*?</Event>", re.S)
_EVENT_TIME = re.compile(r"SystemTime='([^']+)'")
_EVENT_PARAM = re.compile(r"<Data Name='(param\d)'>([^<]*)</Data>")


def _bugchecks():
    """{dump file name (lower): (code, epoch)} of the last BSOD_EVENTS System events 1001 (WER-SystemErrorReporting)."""
    if os.name != "nt":
        return {}
    r = subprocess.run(["wevtutil", "qe", "System", "/q:*[System[(EventID=1001)]]", f"/c:{BSOD_EVENTS}", "/rd:true",
                        "/f:xml"], capture_output=True)
    if r.returncode != 0:
        raise RuntimeError(f"wevtutil exited {r.returncode}: {r.stderr.decode('utf-8', 'replace').strip()[:200]}")
    out = {}
    for ev in _EVENT.findall(r.stdout.decode("utf-8", errors="replace")):
        params = dict(_EVENT_PARAM.findall(ev))
        if "param1" not in params or "param2" not in params:
            continue  # an event 1001 of another provider (Windows Error Reporting of an application)
        stamp = _EVENT_TIME.search(ev)
        t = 0.0
        if stamp:  # UTC
            t = float(calendar.timegm(time.strptime(stamp.group(1)[:19], "%Y-%m-%dT%H:%M:%S")))
        out[os.path.basename(params["param2"].replace("\\", "/")).lower()] = (params["param1"].split(" ")[0], t)
    return out


def _beside(w, t):
    """The job and the GPU holder at the minute of a crash."""
    job = None
    for j in w.jobs.values():
        if j.get("t_start") and j["t_start"] <= t and (not j.get("t_end") or j["t_end"] >= t - 60):
            job = {"id": j["id"], "kind": j["kind"], "params": j["params"], "state": j["state"]}
    holder = None
    for row in w.lock_history:
        if row["t"] <= t:
            holder = row
    return job, holder


def _step_machine(w):
    if _now() - w.dumps_t < MACHINE_EVERY_S:
        return []
    w.dumps_t = _now()
    key = _mtime(limits.MINIDUMP_DIR)
    if key == w.dumps_key:
        return []
    w.dumps_key = key
    try:
        names = [n for n in os.listdir(limits.MINIDUMP_DIR) if n.lower().endswith(".dmp")]
    except OSError:
        names = []
    known = {b["file"] for b in w.bsods}
    codes = _bugchecks() if names else {}
    bsods = []
    for n in names:
        path = f"{limits.MINIDUMP_DIR}/{n}"
        code, t_event = codes.get(n.lower(), ("", 0.0))
        t = os.path.getmtime(path)
        job, holder = _beside(w, t)
        bsods.append({"file": path, "t": t, "t_event": t_event, "code": code, "job": job, "holder": holder})
    w.bsods = sorted(bsods, key=lambda b: -b["t"])
    return [_event("bsod", b) for b in w.bsods if b["file"] not in known] if w.started else []


def _step_sweep(w):
    w.sweep.tick()
    return []


STEPS = (("gpu", _step_gpu), ("runs", _step_runs), ("builds", _step_builds), ("guard", _step_guard),
         ("pipeline", _step_pipeline), ("events", _step_events), ("reports", _step_reports), ("board", _step_board),
         ("disks", _step_disks), ("windows", _step_windows), ("machine", _step_machine), ("sweep", _step_sweep))


def _load_lock_history(w):
    try:
        with open(LOCK_HISTORY, encoding="utf-8") as f:
            rows = f.read().splitlines()
    except OSError:
        return
    for line in rows[-LOCK_HISTORY_KEPT:]:
        try:
            w.lock_history.append(json.loads(line))
        except ValueError:
            continue
    if len(rows) > LOCK_HISTORY_KEPT:  # the file is the panel's own: trimmed to what is kept
        with open(LOCK_HISTORY, "w", encoding="utf-8") as f:
            f.write("\n".join(rows[-LOCK_HISTORY_KEPT:]) + "\n")


def poll():
    """[api.Event] changed since the previous call (the first call reads the state and returns nothing new)."""
    w = _W
    events = []
    with w.lock:
        if not w.started:
            _load_lock_history(w)
        for name, step in STEPS:
            try:
                events += step(w)
                w.errors.pop(name, None)
            except Exception as e:  # noqa: BLE001  a reader's failure is a value on the page, never the watcher's death
                w.errors[name] = f"{name}: {type(e).__name__}: {e}"
        w.started = True
    return events


def note_job(job):
    """Every job change from the server: the machine view puts a crash beside the job of its minute; a scenario job's
    run folder is followed from the tick its job names it."""
    w = _W
    with w.lock:
        w.jobs[job["id"]] = dict(job)
        w.jobs.move_to_end(job["id"])
        while len(w.jobs) > JOBS_KEPT:
            w.jobs.popitem(last=False)
        run = _norm(job.get("run_dir", ""))
        if run and job.get("state") == "running" and run not in w.active and not os.path.exists(f"{run}/result.txt"):
            w.active[run] = {"code": os.path.basename(os.path.dirname(os.path.dirname(run))), "shot": []}


# ---- agents and reports ---------------------------------------------------------------------------------------------
def _report_path(aid):
    path = f"{REPORTS}/{aid}.md"
    return path if os.path.isfile(path) else ""


def _transcript(aid):
    hits = glob.glob(f"{TRANSCRIPTS}/*/*/subagents/agent-{aid}.jsonl")
    return max(hits, key=os.path.getsize).replace("\\", "/") if hits else ""


def last_answer(aid):
    """The agent's last assistant text in its transcript (the whole final report, whatever its length), or ""."""
    path = _transcript(aid)
    if not path:
        return ""
    for raw in reversed(_tail(path, TRANSCRIPT_TAIL_BYTES).splitlines()):
        try:
            rec = json.loads(raw)
        except ValueError:
            continue
        msg = rec.get("message") or {}
        if msg.get("role") != "assistant":
            continue
        texts = [c.get("text", "") for c in msg.get("content", []) if isinstance(c, dict) and c.get("type") == "text"]
        if any(t.strip() for t in texts):
            return "\n".join(texts)
    return ""


def _agent_row(w, aid, run):
    state, _ = _read_json(f"{limits.AGENT_STATE}/{aid}.json", {})
    calls = w.calls.get(aid)
    return {"id": aid, "code": run.get("code", ""), "type": run.get("type", ""), "t0": run.get("t0", 0),
            "t1": run.get("t1", 0), "outcome": run.get("outcome", ""), "calls": state.get("calls", 0),
            "last": calls[-1] if calls else None, "report": _report_path(aid)}


def _view_agents(w, q):
    runs = w.pipeline.get("runs", {})
    aid = q.get("id", "")
    if aid:
        if aid not in runs and aid not in w.calls:
            return {"refused": f"no agent {aid} in {limits.PIPELINE} or the guard log"}
        row = _agent_row(w, aid, runs.get(aid, {}))
        report = ""
        if row["report"]:
            with open(row["report"], encoding="utf-8", errors="replace") as f:
                report = f.read()
        row.update(text=report or last_answer(aid), text_from="reports" if report else "transcript",
                   transcript=_transcript(aid), calls_list=list(w.calls.get(aid, [])))
        return {"agent": row}
    live = [_agent_row(w, a, r) for a, r in runs.items() if not r.get("t1")]
    done = sorted(((a, r) for a, r in runs.items() if r.get("t1")), key=lambda x: -x[1]["t1"])[:RECENT_AGENTS]
    return {"live": sorted(live, key=lambda r: -r["t0"]), "recent": [_agent_row(w, a, r) for a, r in done]}


# ---- views ----------------------------------------------------------------------------------------------------------
def _runs_now(w):
    out = []
    for run, info in w.active.items():
        out.append(dict(api.run_progress(run), code=info["code"], dir=run))
    return out


def _alerts(w):
    out = [f"диск {d['drive']} {d['free_gb']} ГБ < {limits.MIN_FREE_DISK_GB} ГБ" for d in w.disks if d["low"]]
    out += [f"окно-предупреждение: {x['process']} «{x['title']}»" for x in w.windows if x["dialog"]]
    if w.windows_refused:
        out.append(w.windows_refused)
    day = _now() - 24 * 3600
    out += [f"BSOD {b['code'] or '?'} {time.strftime('%m-%d %H:%M', time.localtime(b['t']))}"
            + (f" при задаче {b['job']['id']} ({b['job']['kind']})" if b["job"] else "") for b in w.bsods if b["t"] > day]
    held = [j["id"] for j in w.jobs.values() if j.get("state") == "held"]
    if held:
        out.append(f"задачи held после остановки машины: {len(held)} - «продолжить» вернёт их в очередь")
    out += [f"читатель {e}" for e in w.errors.values()]
    return out


def _now_view(w):
    runs = w.pipeline.get("runs", {})
    return {"t": _now(), "gpu": {"holder": w.holder, "runs": _runs_now(w)}, "builds": list(w.builds.values()),
            "agents": sorted((_agent_row(w, a, r) for a, r in runs.items() if not r.get("t1")), key=lambda r: -r["t0"]),
            "disks": w.disks, "bsod": w.bsods[0] if w.bsods else None, "windows": w.windows, "alerts": _alerts(w)}


def snapshot():
    w = _W
    with w.lock:
        return _now_view(w)


def _seen():
    seen, err = _read_json(SEEN, {})
    return seen, err


def _view_feed(w, q):
    seen, err = _seen()
    if err:
        return {"refused": err}
    if q.get("since"):
        try:
            since, origin = float(q["since"]), "query"
        except ValueError:
            return {"refused": f"since is an epoch, got {q['since']!r}"}
    elif seen.get("feed"):
        since, origin = float(seen["feed"]), "seen.json"
    else:
        since, origin = _now() - FEED_DEFAULT_S, f"{FEED_DEFAULT_S // 3600} h (seen.json has no feed time yet)"
    items = []
    try:
        with open(limits.EVENTS, encoding="utf-8", errors="replace", newline="") as f:
            for row in csv.reader(f):
                if len(row) >= 4 and row[0].isdigit() and int(row[0]) > since:
                    items.append({"t": int(row[0]), "kind": "event", "text": f"{row[1]} {row[2]}", "event": row[1],
                                  "code": row[2], "agent": row[3], "tags": row[4] if len(row) > 4 else ""})
    except OSError as e:
        return {"refused": f"{limits.EVENTS}: {e}"}
    for j in w.jobs.values():
        if j.get("state") in api.TERMINAL and j.get("t_end", 0) > since:
            items.append({"t": j["t_end"], "kind": "job", "text": f"{j['kind']} {j['state']} {j.get('reason', '')}".strip(),
                          "job": j["id"], "state": j["state"], "run_dir": j.get("run_dir", "")})
    for d in w.denies:
        if d["t"] > since:
            items.append({"t": d["t"], "kind": "deny", "text": d["note"] or d["cmd"], "agent": d["agent"],
                          "type": d["type"], "tool": d["tool"]})
    seen_reports = set(seen.get("report", []))
    runs = w.pipeline.get("runs", {})
    for aid, run in runs.items():
        if run.get("t1", 0) > since:
            items.append({"t": run["t1"], "kind": "report", "text": f"{run.get('type', '')} {run.get('code', '')} "
                          f"{run.get('outcome', '')}".strip(), "id": aid, "report": _report_path(aid),
                          "new": aid not in seen_reports})
    for aid, t in w.reports.items():
        if t > since and aid not in runs:
            items.append({"t": t, "kind": "report", "text": f"report {aid}", "id": aid, "report": _report_path(aid),
                          "new": aid not in seen_reports})
    items.sort(key=lambda x: -x["t"])
    unseen = sum(1 for x in items if x["kind"] != "report" or x["new"])
    return {"since": since, "since_from": origin, "items": items[:FEED_MAX], "unseen": unseen}


def _scenario_entry(w, code, path):
    frames = history.frames_dir(code)
    fkey = _mtime(frames)
    latest = history.latest_run(code)
    lkey = _mtime(f"{latest}/result.txt") if latest else None
    hit = w.scenario_cache.get(code)
    if hit and hit[0] == fkey and hit[1] == lkey:
        return dict(hit[2], path=path)
    entry = {"code": code, "path": path, "dir": latest, "t": lkey[0] if lkey else 0, "verdict": "", "result": "",
             "fails": [], "prev": "", "regressed": False, "frames": 0}
    if latest:
        res = history.result_of(latest)
        if res:
            entry.update(verdict=res["verdict"], result=res["result"], fails=res["fails"])
        entry["frames"] = api.run_progress(latest)["n"]
        for run in reversed(history.runs_of(code)):
            if _norm(run) == latest:
                continue
            prev = history.result_of(run)
            if prev and prev["verdict"]:
                entry["prev"] = prev["verdict"]
                break
        entry["regressed"] = entry["verdict"] == "FAIL" and entry["prev"] == "PASS"
    w.scenario_cache[code] = (fkey, lkey, entry)
    return entry


def _scenario_files():
    root = f"{limits.LAND_TREE}/Scenarios"
    return sorted(_norm(p) for p in glob.glob(f"{root}/**/*.scn", recursive=True))


def _view_scenarios(w, q):
    text = q.get("filter", "").lower()
    out = []
    for path in _scenario_files():
        code = os.path.splitext(os.path.basename(path))[0]
        if text and text not in path.lower():
            continue
        out.append(_scenario_entry(w, code, path))
    rank = lambda e: (not e["regressed"], e["verdict"] != "FAIL", -e["t"])
    return {"scenarios": sorted(out, key=rank)}


def file_allowed(path):
    """True only for an existing file under SCRATCH, STUDIO_HOME, AFTMP, or the Scenarios/ and Crashes/ folders of
    LAND_TREE or of a tree under WORKTREE_ROOT."""
    if not path:
        return False
    real = os.path.normcase(os.path.realpath(path))
    if not os.path.isfile(real):
        return False
    under = lambda root: _under(real, os.path.normcase(os.path.realpath(root)))
    if any(under(r) for r in (limits.SCRATCH, limits.STUDIO_HOME, limits.AFTMP,
                              f"{limits.LAND_TREE}/Scenarios", f"{limits.LAND_TREE}/Crashes")):
        return True
    wt = os.path.normcase(os.path.realpath(limits.WORKTREE_ROOT))
    if not _under(real, wt):
        return False
    parts = os.path.relpath(real, wt).replace("\\", "/").split("/")
    return len(parts) >= 3 and parts[1] in ("Scenarios", "Crashes")


def _under(path, root):
    try:
        return os.path.commonpath([path, root]) == root
    except ValueError:  # another drive
        return False


def _view_run(w, q):
    run = _norm(q.get("dir", ""))
    if not run or not os.path.isdir(run) or not _under(os.path.normcase(os.path.realpath(run)),
                                                       os.path.normcase(os.path.realpath(limits.SCRATCH))):
        return {"refused": f"run needs ?dir=<a run folder under {limits.SCRATCH}>, got {q.get('dir', '')!r}"}
    prog = api.run_progress(run)
    lines = history.scenario_lines(run)
    then = history.then_lines(lines)
    frames = [{"name": s, "path": f"{run}/{s}.png", "then": then.get(s, ""), "ref": _ref_of(then.get(s, ""))}
              for s in prog["shot"]]
    caps, diffs = history.instruments_in(run)
    _, boot = history.boot_values(run)
    return {"dir": run, "code": os.path.basename(os.path.dirname(os.path.dirname(run))), "progress": prog,
            "frames": frames, "index": _text(f"{run}/index.txt"), "result": _text(f"{run}/result.txt"),
            "log_tail": _tail(f"{run}/editor.log", LOG_TAIL_BYTES), "boot": boot, "captures": caps, "passdiffs": diffs}


def _text(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


REF_WORDS = ("эталон", "reference")  # a `Тогда` line names its reference after one of these words
_PICTURE = re.compile(r"""[^\s«»"'(),;]+\.(?:png|jpe?g)""", re.I)


def _ref_of(text):
    """The reference picture a `Тогда` line names after «эталон» (a path to a .png/.jpg, absolute or relative to the land
    tree or AFTMP) when that file exists, else "" - most lines name their reference in words; the page shows the text."""
    low = (text or "").lower()
    at = min((low.find(word) for word in REF_WORDS if word in low), default=-1)
    if at < 0:
        return ""
    m = _PICTURE.search(text[at:])
    if not m:
        return ""
    for base in ("", limits.LAND_TREE, limits.AFTMP):
        path = _norm(os.path.join(base, m.group(0)) if base else m.group(0))
        if os.path.isabs(path) and os.path.isfile(path):
            return path
    return ""


def _view_pipeline(w, q):
    p = w.pipeline
    code = q.get("code", "")
    runs = p.get("runs", {})
    feats = []
    for name, f in p.get("features", {}).items():
        pkgs = f.get("packages", {})
        codes = {name} | {f"{name}-{k}" for k in pkgs}
        if code and code not in codes and not name.startswith(code):
            continue
        packages = []
        for key, pk in pkgs.items():
            pcode = f"{name}-{key}"
            packages.append({"key": key, "code": pcode, "name": pk.get("name", ""), "state": pk.get("state", ""),
                             "tree": pk.get("tree", ""), "branch": pk.get("branch", ""), "closes": pk.get("closes", []),
                             "head": pk.get("head", ""), "brief": pk.get("brief", ""),
                             "runs": [dict(id=a, report=_report_path(a), **r) for a, r in runs.items()
                                      if r.get("code") == pcode]})
        feats.append({"code": name, "stage": f.get("stage", ""), "t": f.get("t", 0), "design": f.get("design", ""),
                      "branch": f.get("branch", ""), "note": f.get("note", ""), "packages": packages,
                      "chain": [{"stage": s, "done": pipeline.STAGES.index(s) < pipeline.STAGES.index(f["stage"])
                                 if f.get("stage") in pipeline.STAGES else False, "now": s == f.get("stage")}
                                for s in pipeline.STAGES if s != "dropped"],
                      "runs": [dict(id=a, report=_report_path(a), **r) for a, r in runs.items() if r.get("code") == name]})
    feats.sort(key=lambda x: -x["t"])
    topics = []
    for path, t in p.get("topics", {}).items():
        log = t.get("log", [])
        if code and code not in path and code not in t.get("open", []) and not any(e.get("code") == code for e in log):
            continue
        topics.append({"path": path, "tries": t.get("tries", 0), "tries_max": limits.TOPIC_TRIES,
                       "spent": t.get("tries", 0) >= limits.TOPIC_TRIES, "open": t.get("open", []),
                       "causes": t.get("causes", []), "log": log})
    if not code:
        feats = [f for f in feats if f["stage"] not in ("done", "dropped")]
    return {"stages": list(pipeline.STAGES), "features": feats, "topics": topics, "tries_max": limits.TOPIC_TRIES,
            "outcomes": list(pipeline.TOPIC_OUTCOMES)}


def _view_board(w, q):
    b = w.board
    if not b:
        return {"refused": f"{limits.BOARD_STATE} is not there: nothing mirrors the Notion board to a file (read it with `.claude/tools/notion_board.py counts|queue|card`)"}
    status = q.get("status", "")
    cards = [dict(code=c, **v) for c, v in b.get("board", {}).items() if not status or v.get("status") == status]
    cards.sort(key=lambda c: c.get("upd", ""), reverse=True)
    queued = [x for x in w.pipeline.get("board_queue", []) if not x.get("sent")]
    oldest = min((x.get("t", _now()) for x in queued), default=0)
    return {"counts": _board_counts(b), "cards": cards, "synced": b.get("board_t", 0),
            "queue": {"queued": len(queued), "batch": limits.BOARD_BATCH, "max_age_h": limits.BOARD_MAX_AGE_H,
                      "oldest_h": round((_now() - oldest) / 3600, 1) if queued else 0.0, "items": queued}}


def _view_build(w, q):
    rows = w.ledger[-BUILD_ROWS:]
    log = q.get("log", "")
    if log:
        row = next((r for r in reversed(w.ledger) if _norm(r.get("log", "")) == _norm(log)), None)
        if row is None:
            return {"refused": f"no build with log {log} in {limits.BUILD_LEDGER}"}
        return {"build": dict(_build_row(row, build_gate.state_of(row)), tail=_tail(row.get("log", ""), BUILD_TAIL_BYTES))}
    out = [_build_row(r, build_gate.state_of(r)) for r in reversed(rows)]
    return {"builds": out}


def _has_measure(w, path):
    key = _mtime(path)
    hit = w.measure_cache.get(path)
    if hit and hit[0] == key:
        return hit[1]
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            yes = any(line.strip().split(" ")[0].lower() in api.scn_words.MEASURE for line in f)
    except OSError:
        yes = False
    w.measure_cache[path] = (key, yes)
    return yes


def _view_profile(w, q):
    code = q.get("code", "")
    if code:
        return history.profile(code)
    return {"codes": [os.path.splitext(os.path.basename(p))[0] for p in _scenario_files() if _has_measure(w, p)]}


def _view_debug(w, q):
    idx = w.sweep.index
    return history.debug(q.get("code", ""), {"captures": idx["captures"], "passdiffs": idx["passdiffs"]})


def _view_machine(w, q):
    idx = w.sweep.index
    pm = []
    for path in idx["csv"]:
        key = _mtime(path)
        hit = w.presentmon.get(path)
        if not hit or hit[0] != key:
            hit = (key, history.presentmon_summary(path) if history.presentmon_columns(path) >= 0 else None)
            w.presentmon[path] = hit
        if hit[1]:
            pm.append(hit[1])
    scratch = sorted(({"code": c, "gb": round(s / 1e9, 2)} for c, s in idx["scratch"].items()), key=lambda x: -x["gb"])
    return {"disks": w.disks, "bsods": w.bsods, "gpu_lock": list(w.lock_history)[-100:], "scratch": scratch,
            "scratch_gb": round(sum(idx["scratch"].values()) / 1e9, 1), "presentmon": pm,
            "sweep": {"t": idx["t"], "running": w.sweep.gen is not None}}


VIEW_OF = {"now": lambda w, q: _now_view(w), "feed": _view_feed, "scenarios": _view_scenarios, "run": _view_run,
           "pipeline": _view_pipeline, "agents": _view_agents, "board": _view_board, "build": _view_build,
           "debug": _view_debug, "profile": _view_profile, "machine": _view_machine}
if set(VIEW_OF) != set(api.VIEWS):
    raise ImportError(f"readers: views {sorted(set(VIEW_OF) ^ set(api.VIEWS))} differ from api.VIEWS")
UNLOCKED = ("run", "debug")  # views that read files only: a long parse never holds the watcher's lock


def view(name, query):
    """One of api.VIEWS; an unknown name or a bad query -> {"refused": reason}, never an exception."""
    fn = VIEW_OF.get(name)
    if fn is None:
        return {"refused": f"no view {name!r}; views: {', '.join(api.VIEWS)}"}
    w = _W
    q = dict(query or {})
    try:
        if name in UNLOCKED:
            return fn(w, q)
        if name == "profile" and q.get("code"):
            return history.profile(q["code"])  # the first look at a code parses its runs (0.5 s for 7 runs, 12-15)
        with w.lock:
            return fn(w, q)
    except Exception as e:  # noqa: BLE001  a view's failure is the page's text, not a dropped connection
        return {"refused": f"{name}: {type(e).__name__}: {e}"}
