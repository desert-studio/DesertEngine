#!/usr/bin/env python3
"""studio_panel.readers - every view of the studio panel, read from the files the tools already write (STUDIO-PANEL
package B; the protocol is api.Readers, the server calls only snapshot / view / poll / file_allowed / note_job).

Read only: each file keeps its one writer (play_scenario, build_land / build_gate, studio / pipeline, agent_guard,
notion_board, Windows, the progress records of .claude/tools/progress.py). The panel writes only under
limits.PANEL_HOME: cache/<CODE>.json (history.py), cache/gpu_lock.jsonl (the GPU holder's history - nobody else records
it, and a BSOD wipes the memory) and cache/power.jsonl (the sleeps of the PC: the event log keeps them, the panel names
the work they cut).

The chains (STUDIO-PANEL-UX): every long wrapper step writes ONE progress record (land > build, land > ratchet >
scenario, linked by `parent`). The readers derive, never store: the tree, "lost" (progress.state_of), the stall, the
sleep inside, the ETA (history.ratchet_eta) - into api.Activity, one per record, a root carrying its whole chain.

Views (api.VIEWS; JSON fields the page draws):
  now       api.NowView: {"t", "chains": [Activity], "recent": [Activity], "gpu": {"holder": api.gpu_holder() | null,
             "chain": [str], "runs": [RunNow]}, "builds": [Activity], "agents": [AgentRow], "disks": [Disk],
             "windows": [api.Window], "sleeps": [api.Sleep], "bsod": Bsod | null, "alerts": [str]}
            RunNow {"code", "dir", "n", "m", "last", "verdict", "result", "steps", "shot"} (api.run_progress)
            BuildRow {"tree", "log", "why", "head", "t", "state", "phase", "n", "m", "errors", "rc", "minutes"}
            AgentRow {"id", "code", "type", "t0", "t1", "outcome", "calls", "last": Call | null, "report": path | ""}
            Call {"t", "tool", "decision", "note", "cmd"};  Disk {"drive", "free_gb", "total_gb", "low"}
            Bsod {"file", "t", "code", "job": {"id", "kind", "params", "state"} | null, "holder": {...} | null,
                  "records": [{"id", "kind", "title"}] (the progress records running at its minute)}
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
  build     ?log=<log path> -> {"builds": [BuildRow], "records": [Activity of kind build]} |
            {"build": BuildRow | {} + "tail": str + "record": Activity | null}
  debug     ?code=<CODE> -> history.debug
  profile   ?code=<CODE> -> history.profile | {"codes": [codes whose scenario has a Мерило line]}
  machine   -> {"disks", "bsods", "sleeps": [api.Sleep], "gpu_lock", "scratch": [{"code", "gb"}], "presentmon": [...],
             "sweep"}

Events (poll): gpu {holder}; run RunNow + {"state": "running" | "ended" | "stopped"}; frame {"code", "dir", "frame",
"path"}; progress Activity (a root chain changed); build Activity (a build record changed); power api.Sleep (detected at
the wake, then again with its event-log details); agent {"id", "code", "type", "last"}; deny Call + {"agent", "type"};
pipeline {"stages": {stage: n}}; report {"id", "code", "type", "outcome", "report"}; feed {"t", "event", "code", "agent",
"tags"}; board {"counts"}; disk Disk; window api.Window (appeared, changed its iconic flag, or gone: "gone": true); bsod
Bsod; profile {"code", "dir"}.
"""
import calendar
import collections
import csv
import glob
import html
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
from api import limits, progress  # noqa: E402
import build_gate  # noqa: E402  (.claude/tools, put on the path by api) the ledger of allowed builds, its own rule
import pipeline  # noqa: E402  the stage chain and the topic outcomes have one home

REPORTS = limits.STUDIO_HOME + "/reports"          # agent_guard.py: <agent id>.md, only for a report over the limit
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
POWER_LOG = limits.PANEL_HOME + "/cache/power.jsonl"  # one api.Sleep per line, kept limits.PROGRESS_KEEP_H
POWER_DETAIL_EVERY_S = 5     # a sleep seen at the wake asks the event log this often (wevtutil 36 ms, 12-16) ...
POWER_DETAIL_WAIT_S = 120    # ... until Power-Troubleshooter 1 (logged a second or more after the wake) answers
POWER_MATCH_S = 120          # a logged sleep and a detected or known one whose starts are this close are one sleep
CHAIN_STALL = "chain"        # limits.STALL_MINUTES key of a step that only waits on its children
STALL_CLASS = {"scenario": "scenario", "build": "build", "land": CHAIN_STALL, "ratchet": CHAIN_STALL}
if set(STALL_CLASS) != set(progress.KINDS) or not set(STALL_CLASS.values()) <= set(limits.STALL_MINUTES):
    raise ImportError(f"readers: STALL_CLASS {sorted(STALL_CLASS)} does not cover progress.KINDS {sorted(progress.KINDS)} "
                      f"with limits.STALL_MINUTES keys {sorted(limits.STALL_MINUTES)}")
LIVE = ("running", "waiting")  # progress.state_of of a record whose writer still runs
TICKING = ("elapsed_s", "item_elapsed_s", "eta_s", "last_life", "slept_s")  # Activity fields that move every tick:
#                                                                             not a change worth an event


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
        self.prog_keys = {}         # progress record id -> (mtime, size) of its file at its last read
        self.recs = {}              # progress record id -> the record
        self.prog_bad = {}          # record id -> why its file does not load (another version, broken JSON)
        self.kids = {}              # record id -> [child record ids] in start order
        self.roots = {}             # root record id -> its Activity this tick (live roots, roots of PANEL_RECENT_H)
        self.root_keys = {}         # root id -> the key its cached Activity was built at (an ended chain is built once)
        self.prog_sigs = {}         # record id -> the signature of its last progress / build event
        self.parsed_logs = {}       # build log -> ((mtime, size), api.parse_build_log of it)
        self.window_since = {}      # (pid, title, cls, flag) -> when a dialog / iconic window was first seen
        self.power_gap = None       # wall minus awake seconds at the previous tick (a jump = the PC slept)
        self.power_key = None       # (mtime, size) of power.jsonl at its last read
        self.power_broken = ""      # why lines of that read were skipped: refused every tick until the file changes
        self.sleeps = []            # [api.Sleep] of power.jsonl, oldest first
        self.power_pending = None   # a sleep seen at the wake waiting for its event-log details {"sleep", "asked", "until"}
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


def _ledger(w):
    """build_gate's history of allowed builds, re-read when the ledger file moved. Whether a build runs is asked of the
    build progress records only (api.builds_running); a ledger row is history."""
    key = _mtime(limits.BUILD_LEDGER)
    if key != w.ledger_key:
        w.ledger_key, w.ledger = key, build_gate.ledger()
    return w.ledger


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
    t = _now()
    flagged = {key(x) + (flag,) for x in now for flag in ("dialog", "iconic") if x[flag]}
    w.window_since = {k: w.window_since.get(k, t) for k in flagged}  # a stall's `since`: the window first seen so
    if not w.started:
        return []
    events = [_event("window", x) for k, x in new.items() if k not in old or old[k]["iconic"] != x["iconic"]]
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
    """The job, the GPU holder and the progress records at the minute of a crash."""
    job = None
    for j in w.jobs.values():
        if j.get("t_start") and j["t_start"] <= t and (not j.get("t_end") or j["t_end"] >= t - 60):
            job = {"id": j["id"], "kind": j["kind"], "params": j["params"], "state": j["state"]}
    holder = None
    for row in w.lock_history:
        if row["t"] <= t:
            holder = row
    return job, holder, _records_across(w, t - 60, t)


def _records_across(w, t0, t1):
    """[{"id", "kind", "title"}] of the progress records that ran across [t0, t1] (a lost one up to its last beat)."""
    return [{"id": r["id"], "kind": r["kind"], "title": r["title"]} for r in w.recs.values()
            if r["t_start"] < t1 and (r.get("t_end") or r.get("t_beat") or r["t_start"]) > t0]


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
        job, holder, records = _beside(w, t)
        bsods.append({"file": path, "t": t, "t_event": t_event, "code": code, "job": job, "holder": holder,
                      "records": records})
    w.bsods = sorted(bsods, key=lambda b: -b["t"])
    return [_event("bsod", b) for b in w.bsods if b["file"] not in known] if w.started else []


def _step_sweep(w):
    w.sweep.tick()
    return []


# ---- sleeps of the PC (STUDIO-PANEL-UX D6) --------------------------------------------------------------------------
def _clock(t):
    return time.strftime("%H:%M", time.localtime(t))


def _length(seconds):
    minutes = int(round(seconds / 60))
    return f"{minutes // 60} ч {minutes % 60} мин" if minutes >= 60 else f"{minutes} мин"


def _utc(stamp):
    """Epoch of an event-log time `2026-12-15T22:53:17.4614015Z` (UTC)."""
    whole = float(calendar.timegm(time.strptime(stamp[:19], "%Y-%m-%dT%H:%M:%S")))
    frac = stamp[19:].rstrip("Z")
    return whole + (float("0" + frac) if frac.startswith(".") else 0.0)


def _iso(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))


_SYSTEM = re.compile(r"<Provider Name='([^']+)'.*?<EventID>(\d+)</EventID>.*?SystemTime='([^']+)'", re.S)
_DATA = re.compile(r"<Data Name='([^']+)'>([^<]*)</Data>")
_MESSAGE = re.compile(r"<Message>(.*?)</Message>", re.S)
KERNEL_POWER = "Microsoft-Windows-Kernel-Power"            # 42 sleep entered (its Reason), 187 SetSuspendState caller
POWER_TROUBLESHOOTER = "Microsoft-Windows-Power-Troubleshooter"  # 1: SleepTime, WakeTime, the wake source


def _message_value(ev):
    """The value of the last line of an event's rendered message: «Причина: Application API» -> "Application API".
    The message frame is in the system's language, the inserted value is not (12-16: a Russian Windows)."""
    m = _MESSAGE.search(ev)
    if not m:
        return ""
    lines = [x.strip() for x in html.unescape(m.group(1)).splitlines() if x.strip()]
    return lines[-1].rsplit(": ", 1)[-1].strip() if lines and ": " in lines[-1] else ""


def _logged_sleeps(t0, t1):
    """[api.Sleep] the Windows event log knows with a wake in [t0, t1]: Power-Troubleshooter 1 gives the span and the
    wake source, Kernel-Power 42 at the sleep its reason, Kernel-Power 187 the process that called SetSuspendState.
    Measured 12-16: 36 ms. Elsewhere there is no such log: []."""
    if os.name != "nt":
        return []
    query = (f"*[System[((Provider[@Name='{KERNEL_POWER}'] and (EventID=42 or EventID=187)) or "
             f"(Provider[@Name='{POWER_TROUBLESHOOTER}'] and EventID=1)) and "
             f"TimeCreated[@SystemTime>='{_iso(t0 - POWER_MATCH_S)}']]]")
    r = subprocess.run(["wevtutil", "qe", "System", f"/q:{query}", "/f:RenderedXml"], capture_output=True)
    if r.returncode != 0:
        raise RuntimeError(f"wevtutil (sleeps) exited {r.returncode}: "
                           f"{r.stderr.decode('utf-8', 'replace').strip()[:200]}")
    reasons, callers, spans = [], [], []
    for ev in _EVENT.findall(r.stdout.decode("utf-8", errors="replace")):
        head = _SYSTEM.search(ev)
        if not head:
            continue
        provider, eid, t = head.group(1), int(head.group(2)), _utc(head.group(3))
        data = dict(_DATA.findall(ev))
        if provider == KERNEL_POWER and eid == 42:
            reasons.append((t, _message_value(ev)))
        elif provider == KERNEL_POWER and eid == 187:
            callers.append((t, os.path.basename(data.get("ApiCallerName", "").replace("\\", "/"))))
        elif provider == POWER_TROUBLESHOOTER and eid == 1 and data.get("SleepTime") and data.get("WakeTime"):
            spans.append((_utc(data["SleepTime"]), _utc(data["WakeTime"]),
                          data.get("WakeSourceText") or _message_value(ev)))
    out = []
    for t_sleep, t_wake, source in spans:
        if not t0 <= t_wake <= t1 + POWER_MATCH_S:
            continue
        near = lambda rows, lo, hi: next((v for t, v in reversed(rows) if lo <= t <= hi and v), "")
        out.append({"t_sleep": t_sleep, "t_wake": t_wake, "wake_source": source,
                    "reason": near(reasons, t_sleep - 60, t_wake), "caller": near(callers, t_sleep - 60, t_sleep + 5),
                    "during": []})
    return out


def _load_sleeps():
    """([api.Sleep] of power.jsonl oldest first, "" or why some lines were skipped); lines older than
    limits.PROGRESS_KEEP_H are dropped from the panel's own file."""
    try:
        with open(POWER_LOG, encoding="utf-8") as f:
            rows = f.read().splitlines()
    except FileNotFoundError:
        return [], ""
    horizon = _now() - limits.PROGRESS_KEEP_H * 3600
    kept, bad = [], 0
    for line in rows:
        try:
            s = json.loads(line)
        except ValueError:
            bad += 1
            continue
        if s.get("t_wake", 0) >= horizon:
            kept.append(s)
    if len(kept) + bad < len(rows):
        with open(POWER_LOG, "w", encoding="utf-8") as f:
            f.write("".join(json.dumps(s, ensure_ascii=False) + "\n" for s in kept))
    return sorted(kept, key=lambda s: s["t_sleep"]), f"{POWER_LOG}: {bad} line(s) are not JSON" if bad else ""


def _keep_sleep(w, sleep):
    """Appends one finished api.Sleep to power.jsonl and to the watcher's list."""
    os.makedirs(os.path.dirname(POWER_LOG), exist_ok=True)
    with open(POWER_LOG, "a", encoding="utf-8") as f:
        f.write(json.dumps(sleep, ensure_ascii=False) + "\n")
    w.sleeps = sorted(w.sleeps + [sleep], key=lambda s: s["t_sleep"])
    w.power_key = _mtime(POWER_LOG)


def _known_sleep(w, t_sleep):
    return any(abs(s["t_sleep"] - t_sleep) < POWER_MATCH_S for s in w.sleeps)


def _all_sleeps(w):
    return w.sleeps + ([w.power_pending["sleep"]] if w.power_pending else [])


def _during(recs, t0, t1):
    """Ids of the records that ran across [t0, t1]. A live record runs to t1: its last beat was written before the
    sleep, so its beat says nothing about whether the sleep stopped it."""
    def until(r):
        if r.get("t_end"):
            return r["t_end"]
        return t1 if progress.state_of(r) in LIVE else r.get("t_beat") or r["t_start"]
    return [r["id"] for r in recs if r["t_start"] < t1 and until(r) > t0]


def _step_power(w):
    """A sleep is a jump of (wall - awake) between two ticks above limits.SLEEP_GAP_S (QueryUnbiasedInterruptTime does
    not count a sleep; the wall clock does). At the server's start the event log is asked back to the oldest open
    progress record. A sleep is an event at once; its reason, caller and wake source follow from the event log."""
    key = _mtime(POWER_LOG)
    if key != w.power_key:
        w.power_key = key
        w.sleeps, w.power_broken = _load_sleeps()
    if w.power_broken:
        raise RuntimeError(w.power_broken)
    now = _now()
    gap = now - progress.awake_s()
    if w.power_gap is None:
        w.power_gap = gap
        recs = progress.load_all()
        open_since = [r["t_start"] for r in recs if not r.get("t_end")]
        if open_since:
            for sleep in _logged_sleeps(max(min(open_since), now - limits.PROGRESS_KEEP_H * 3600), now):
                if not _known_sleep(w, sleep["t_sleep"]):
                    _keep_sleep(w, dict(sleep, during=_during(recs, sleep["t_sleep"], sleep["t_wake"])))
        return []
    events = []
    jump, w.power_gap = gap - w.power_gap, gap
    if jump > limits.SLEEP_GAP_S:
        sleep = {"t_sleep": now - jump, "t_wake": now, "reason": "", "wake_source": "", "caller": "",
                 "during": _during(w.recs.values(), now - jump, now)}
        w.power_pending = {"sleep": sleep, "asked": 0.0, "until": now + POWER_DETAIL_WAIT_S}
        events.append(_event("power", sleep))
    pending = w.power_pending
    if pending is None or now - pending["asked"] < POWER_DETAIL_EVERY_S:
        return events
    pending["asked"] = now
    sleep, failed = pending["sleep"], ""
    try:
        logged = _logged_sleeps(sleep["t_sleep"] - POWER_MATCH_S, now)
    except RuntimeError as e:
        logged, failed = [], str(e)
    hit = next((s for s in logged if abs(s["t_sleep"] - sleep["t_sleep"]) < POWER_MATCH_S), None)
    if hit is None and now < pending["until"] and os.name == "nt":
        if failed:
            raise RuntimeError(failed)
        return events
    if hit is not None:
        sleep = dict(sleep, **{k: hit[k] for k in ("t_sleep", "t_wake", "reason", "wake_source", "caller")},
                     during=_during(w.recs.values(), hit["t_sleep"], hit["t_wake"]))
    w.power_pending = None
    _keep_sleep(w, sleep)
    events.append(_event("power", sleep))
    if failed:
        raise RuntimeError(failed + " - the sleep is kept without its reason and wake source")
    return events


# ---- the chains: progress records as api.Activity (STUDIO-PANEL-UX D2, D7, D16) --------------------------------------
def _short(rec):
    """The name a chain step is shown by: a scenario's code, else the title without a leading word naming its own
    kind ("ratchet LAND-FLICKER" -> "LAND-FLICKER", "посадка A+B" -> "A+B")."""
    title = rec.get("title", "")
    if rec["kind"] == "scenario":
        return os.path.splitext(os.path.basename(title.replace("\\", "/")))[0] or title
    words = title.split(" ", 1)
    if len(words) == 2 and words[0].casefold() in (rec["kind"].casefold(), progress.KINDS[rec["kind"]].casefold()):
        return words[1]
    return title


def _chain_title(rec):
    return f"{progress.KINDS[rec['kind']]} {_short(rec)}"


def _newest_file(run_dir):
    """(mtime, name) of the newest file of a run folder (editor.log grows in place, frames and replies appear)."""
    best = (0.0, "")
    try:
        with os.scandir(run_dir) as it:
            for e in it:
                try:
                    if e.is_file(follow_symlinks=False):
                        best = max(best, (e.stat(follow_symlinks=False).st_mtime, e.name))
                except OSError:
                    continue
    except OSError:
        pass  # not made yet: play_scenario sets run_dir after the folder exists, a deleted run has no life to show
    return best


def _build_info(w, log):
    key = _mtime(log)
    hit = w.parsed_logs.get(log)
    if not hit or hit[0] != key:
        hit = (key, api.parse_build_log(_build_text(log)))
        w.parsed_logs[log] = hit
    return {k: hit[1][k] for k in ("phase", "n", "m", "errors")}


def _slept(w, t0, t1):
    """Seconds of [t0, t1] the PC slept."""
    return sum(max(0.0, min(t1, s["t_wake"]) - max(t0, s["t_sleep"])) for s in _all_sleeps(w))


def _activity(w, rid, now, holding, job):
    """(api.Activity of record `rid` with its children, (last sign of life of its subtree, what gave it))."""
    rec = w.recs[rid]
    kind = rec["kind"]
    state = progress.state_of(rec)
    job = rec.get("job") or job  # a child of an Oasis job's chain belongs to that job too
    built = [_activity(w, c, now, holding, job) for c in w.kids.get(rid, [])]
    live = state in LIVE
    end = rec.get("t_end") or 0.0
    t1 = end or (now if live else rec.get("t_beat") or rec["t_start"])
    awake_ref = progress.awake_s() if live else rec.get("awake_beat", 0.0)
    item_elapsed = max(0.0, awake_ref - rec.get("awake_item", 0.0)) if rec.get("item") else 0.0
    done = rec.get("done", [])
    ended = [d for d in done if not history.cut_by_sleep(d["verdict"])]
    run_dir, log = rec.get("run_dir", ""), rec.get("log", "")
    life = [(rec.get("t_beat") or rec["t_start"], "запись хода")]
    log_key = _mtime(log) if log else None
    if log_key:
        life.append((log_key[0], os.path.basename(log)))
    if run_dir:
        life.append(_newest_file(run_dir))
    life += [x[1] for x in built]
    last = max(life)
    stalls = []
    if state == "lost":
        stalls.append({"kind": "lost", "since": rec.get("t_beat") or rec["t_start"], "until": 0.0,
                       "text": f"{api.STALL_KINDS['lost']}: запись не закрыта, её процесс пропал "
                               f"(последний признак жизни {_clock(rec.get('t_beat') or rec['t_start'])})"})
    elif live:
        silent = now - last[0] - _slept(w, last[0], now)
        if silent > limits.STALL_MINUTES[STALL_CLASS[kind]] * 60:
            stalls.append({"kind": "silent", "since": last[0], "until": 0.0,
                           "text": f"{api.STALL_KINDS['silent']} {int(silent // 60)} мин "
                                   f"(последний признак жизни {_clock(last[0])}, {last[1]})"})
        if rid in holding:
            for x in w.windows:
                for flag in ("dialog", "iconic"):
                    if x[flag]:
                        stalls.append({"kind": flag, "since": w.window_since.get((x["pid"], x["title"], x["cls"], flag),
                                                                                 now),
                                       "until": 0.0, "text": f"{api.STALL_KINDS[flag]}: {x['process']} «{x['title']}»"})
    for s in _all_sleeps(w):
        if s["t_wake"] > rec["t_start"] and s["t_sleep"] < t1:
            stalls.append({"kind": "sleep", "since": s["t_sleep"], "until": s["t_wake"],
                           "text": f"ПК спал {_clock(s['t_sleep'])}–{_clock(s['t_wake'])}, "
                                   f"{_length(s['t_wake'] - s['t_sleep'])}"
                                   + (f" ({s['reason']})" if s.get("reason") else "")})
    act = {
        "id": rid, "kind": kind, "label": progress.KINDS[kind], "title": rec.get("title", ""), "state": state,
        "wait": rec.get("wait", ""), "pid": int(rec.get("pid") or 0), "job": job, "tree": rec.get("tree", ""),
        "log": log, "run_dir": run_dir, "t_start": rec["t_start"], "t_end": end,
        "elapsed_s": round(t1 - rec["t_start"], 1), "slept_s": round(_slept(w, rec["t_start"], t1), 1),
        "steps": rec.get("steps", []), "k": rec.get("k", 0), "n": rec.get("n", 0), "item": rec.get("item", ""),
        "item_elapsed_s": round(item_elapsed, 1), "done_n": len(ended),
        "reds": [{"item": d["item"], "verdict": d["verdict"]} for d in ended if not d["verdict"].startswith("PASS")],
        "eta_s": round(history.ratchet_eta(rec.get("items", []), rec.get("item", ""), item_elapsed, done), 1)
        if kind == "ratchet" else -1.0,
        "line": rec.get("line", ""), "line_k": rec.get("line_k", 0), "line_n": rec.get("line_n", 0),
        "frames": {k: v for k, v in api.run_progress(run_dir).items() if k in ("n", "m", "last")}
        if kind == "scenario" and run_dir else {},
        "build": _build_info(w, log) if kind == "build" and log else {},
        "last_life": last[0], "stalls": stalls, "children": [x[0] for x in built],
    }
    return act, last


def _subtree(w, rid):
    out, todo = [], [rid]
    while todo:
        r = todo.pop()
        out.append(r)
        todo += w.kids.get(r, [])
    return out


def _walk(act):
    yield act
    for child in act["children"]:
        yield from _walk(child)


def _signature(act):
    """What an event is worth: the Activity and its children without their ticking numbers (a stall's text carries
    its minutes, so an open stall is an event a minute)."""
    return json.dumps({k: v for k, v in act.items() if k not in TICKING and k != "children"}, sort_keys=True,
                      ensure_ascii=False) + "[" + ",".join(_signature(c) for c in act["children"]) + "]"


def _ended_at(act):
    """When a root stopped: its end, or a lost one's last sign of life; 0 while it runs."""
    return act["t_end"] or (act["last_life"] if act["state"] == "lost" else 0.0)


def _step_progress(w):
    """Every tick: a stat of the record files, a re-read of the changed ones, the tree by `parent`, the Activity of each
    live root and of each root ended within limits.PANEL_RECENT_H (an ended chain is built once per change of its
    files). A changed root is a `progress` event, a changed build record also a `build` event."""
    root = progress.root()
    try:
        names = [n for n in os.listdir(root) if n.endswith(".json")]
    except FileNotFoundError:
        names = []  # no wrapper step ever wrote a record on this machine
    present = set()
    for name in names:
        rid = name[:-len(".json")]
        key = _mtime(f"{root}/{name}")
        if key is None:
            continue  # deleted by a writer's prune between the listing and the stat
        present.add(rid)
        if w.prog_keys.get(rid) == key:
            continue
        w.prog_keys[rid] = key
        rec = progress.load(rid)
        if rec is None:
            w.recs.pop(rid, None)
            w.prog_bad[rid] = f"запись хода {root}/{name} не читается (не JSON или не версия {progress.V})"
        else:
            w.recs[rid] = rec
            w.prog_bad.pop(rid, None)
    for rid in [r for r in w.prog_keys if r not in present]:
        w.prog_keys.pop(rid)
        w.recs.pop(rid, None)
        w.prog_bad.pop(rid, None)
    kids, roots = collections.defaultdict(list), []
    for rid, rec in sorted(w.recs.items(), key=lambda x: x[1]["t_start"]):
        parent = rec.get("parent") or ""
        (kids[parent] if parent in w.recs else roots).append(rid)
    w.kids = kids
    holding, rid = set(), (w.holder or {}).get("record", "")
    while rid in w.recs and rid not in holding:
        holding.add(rid)
        rid = w.recs[rid].get("parent") or ""
    now = _now()
    horizon = now - limits.PANEL_RECENT_H * 3600
    sleeps_key = tuple((s["t_sleep"], s["t_wake"], s.get("reason", "")) for s in _all_sleeps(w))
    acts, events = {}, []
    for rid in roots:
        tree = _subtree(w, rid)
        recs = [w.recs[r] for r in tree]
        if all(r.get("t_end") for r in recs):
            if max(r["t_end"] for r in recs) < horizon:
                continue
            key = (tuple(w.prog_keys[r] for r in tree), sleeps_key)
            if w.root_keys.get(rid) == key and rid in w.roots:
                acts[rid] = w.roots[rid]
                continue
        else:
            key = None
        act = _activity(w, rid, now, holding, "")[0]
        if act["state"] not in LIVE and _ended_at(act) < horizon:
            continue  # a chain lost long ago: the history views name it, «Сейчас» does not
        acts[rid] = act
        w.root_keys[rid] = key
        for node in _walk(act):
            if node is not act and node["kind"] != "build":
                continue
            sig = _signature(node)
            if w.prog_sigs.get(node["id"]) != sig:
                w.prog_sigs[node["id"]] = sig
                if w.started:
                    events.append(_event("progress" if node is act else "build", node))
    w.roots = acts
    known = set(w.recs)
    w.prog_sigs = {r: s for r, s in w.prog_sigs.items() if r in known}
    w.root_keys = {r: k for r, k in w.root_keys.items() if r in acts}
    logs = {r.get("log", "") for r in w.recs.values()}
    w.parsed_logs = {log: hit for log, hit in w.parsed_logs.items() if log in logs}
    return events


STEPS = (("gpu", _step_gpu), ("runs", _step_runs), ("guard", _step_guard), ("pipeline", _step_pipeline),
         ("events", _step_events), ("reports", _step_reports), ("board", _step_board), ("disks", _step_disks),
         ("windows", _step_windows), ("power", _step_power), ("progress", _step_progress), ("machine", _step_machine),
         ("sweep", _step_sweep))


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


def _chains(w, seen):
    """Live roots (newest start first), then roots ended within limits.PANEL_RECENT_H the owner has not marked seen:
    their id among seen.json's "report" keys, or their end before its "feed" time."""
    live = [a for a in w.roots.values() if a["state"] in LIVE]
    marked, feed = set(seen.get("report", [])), float(seen.get("feed") or 0)
    unseen = [a for a in w.roots.values() if a["state"] not in LIVE and a["id"] not in marked and _ended_at(a) > feed]
    return sorted(live, key=lambda a: -a["t_start"]) + sorted(unseen, key=lambda a: -_ended_at(a))


def _alerts(w, chains):
    """Only what is wrong NOW: a low disk, a warning window, a minimized GPU window, an open stall or a lost chain,
    held jobs, unreadable records, a failing reader. A BSOD or a sleep of the past is history (machine and feed views)."""
    out = [f"диск {d['drive']} {d['free_gb']} ГБ < {limits.MIN_FREE_DISK_GB} ГБ" for d in w.disks if d["low"]]
    out += [f"{api.STALL_KINDS['dialog']}: {x['process']} «{x['title']}»" for x in w.windows if x["dialog"]]
    out += [f"{api.STALL_KINDS['iconic']}: {x['process']} «{x['title']}» - прогон стоит, пока окно не развернут"
            for x in w.windows if x["iconic"]]
    if w.windows_refused:
        out.append(w.windows_refused)
    for chain in chains:
        for node in _walk(chain):
            out += [f"{_chain_title(node)}: {st['text']}" for st in node["stalls"]
                    if st["kind"] in ("silent", "lost")]
    held = [j["id"] for j in w.jobs.values() if j.get("state") == "held"]
    if held:
        out.append(f"задачи held после остановки машины: {len(held)} - «продолжить» вернёт их в очередь")
    out += list(w.prog_bad.values())
    out += [f"читатель {e}" for e in w.errors.values()]
    return out


def _gpu_chain(w):
    """The titles from the root to the record holding the GPU lock: ["Ратчет LAND-FLICKER", "Прогон GRASS-FINAL"]."""
    path, rid = [], (w.holder or {}).get("record", "")
    while rid in w.recs and rid not in path:
        path.append(rid)
        rid = w.recs[rid].get("parent") or ""
    return [_chain_title(w.recs[r]) for r in reversed(path)]


def _now_view(w):
    runs = w.pipeline.get("runs", {})
    seen, err = _seen()
    chains = _chains(w, seen)
    alerts = _alerts(w, chains) + ([f"seen.json: {err}"] if err else [])
    horizon = _now() - limits.PANEL_RECENT_H * 3600
    recent = sorted((a for a in w.roots.values() if a["state"] not in LIVE), key=lambda a: -_ended_at(a))
    builds = [n for a in w.roots.values() for n in _walk(a) if n["kind"] == "build" and n["state"] in LIVE]
    return {"t": _now(), "chains": chains, "recent": recent,
            "gpu": {"holder": w.holder, "chain": _gpu_chain(w), "runs": _runs_now(w)}, "builds": builds,
            "agents": sorted((_agent_row(w, a, r) for a, r in runs.items() if not r.get("t1")), key=lambda r: -r["t0"]),
            "disks": w.disks, "windows": w.windows,
            "sleeps": [s for s in _all_sleeps(w) if s["t_wake"] >= horizon],
            "bsod": w.bsods[0] if w.bsods else None, "alerts": alerts}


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
        return {"refused": f"{limits.BOARD_STATE} is not read (no `notion_board.py sync` yet)"}
    status = q.get("status", "")
    cards = [dict(code=c, **v) for c, v in b.get("board", {}).items() if not status or v.get("status") == status]
    cards.sort(key=lambda c: c.get("upd", ""), reverse=True)
    queued = [x for x in w.pipeline.get("board_queue", []) if not x.get("sent")]
    oldest = min((x.get("t", _now()) for x in queued), default=0)
    return {"counts": _board_counts(b), "cards": cards, "synced": b.get("board_t", 0),
            "queue": {"queued": len(queued), "batch": limits.BOARD_BATCH, "max_age_h": limits.BOARD_MAX_AGE_H,
                      "oldest_h": round((_now() - oldest) / 3600, 1) if queued else 0.0, "items": queued}}


def _build_records(w):
    """Every build Activity of the chains this tick holds (live, or ended within limits.PANEL_RECENT_H), newest first."""
    return sorted((n for a in w.roots.values() for n in _walk(a) if n["kind"] == "build"), key=lambda n: -n["t_start"])


def _view_build(w, q):
    """The ledger's rows (the history of allowed builds) beside the build progress records (what ran, whoever started
    it: a build with no ledger row - 12-15 23:43 - still has its record)."""
    ledger = _ledger(w)
    records = _build_records(w)
    log = q.get("log", "")
    if log:
        row = next((r for r in reversed(ledger) if _norm(r.get("log", "")) == _norm(log)), None)
        record = next((a for a in records if _norm(a["log"]) == _norm(log)), None)
        if row is None and record is None:
            return {"refused": f"no build with log {log} in {limits.BUILD_LEDGER} or the build progress records"}
        built = _build_row(row, build_gate.state_of(row)) if row else {}
        return {"build": dict(built, tail=_tail(log, BUILD_TAIL_BYTES), record=record)}
    out = [_build_row(r, build_gate.state_of(r)) for r in reversed(ledger[-BUILD_ROWS:])]
    return {"builds": out, "records": records}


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
    return {"disks": w.disks, "bsods": w.bsods, "sleeps": _all_sleeps(w), "gpu_lock": list(w.lock_history)[-100:],
            "scratch": scratch,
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
