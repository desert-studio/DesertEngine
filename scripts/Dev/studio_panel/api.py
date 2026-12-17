#!/usr/bin/env python3
"""studio_panel.api - the contract of the studio panel (STUDIO-PANEL, GOALS.md section 11). Written in full by the
architect, committed by the lead before any package starts, edited by no package (a needed change is a
CONTRACT-BREAK line in the package's report). Everything two packages must agree on lives here and only here:

  1. the HTTP API (routes, JSON shapes) shared by the server (package A), the page (C), the readers (B) and the CLI
     scripts/Dev/oasis.py (A);
  2. the job kinds: what each action RUNS (`command_of`) - the very entry points the lead and the agents call today
     (play_scenario.py, build_land.sh, ngfx.py, ngfx-ui, studio.py ratchet, frames_triage.py), so
     every guard inside them keeps holding - its resource class, and the PreToolUse payload the hook chain of
     .claude/settings.json judges before the job starts (`hook_payload`);
  3. the derived scenario of a view / capture run (`derived_scenario`): the scenario's own lines plus one line in
     play_scenario.py's own words - no new flag in play_scenario;
  4. the job record (Job), the event (Event), the warning window (Window);
  5. the progress of a scenario run read from its folder (`run_progress`) and of a build from its log
     (`parse_build_log`) - from what the tools write today;
  6. the two machine facts both the scheduler (A) and the page (B, C) show: who holds the GPU, which builds run;
  7. the Readers protocol (B implements, A calls) and the VIEWS names (B fills, C draws).

Numbers and paths are limits.py's (PANEL_*, GPU_LOCK, AFTMP, MINIDUMP_DIR, SCRATCH, STUDIO_HOME, ...).

HTTP (127.0.0.1:limits.PANEL_PORT only; JSON, UTF-8; a refusal is HTTP 409 {"refused": "<reason>"}, an unknown route
404 {"refused": "no route <path>"} - never an empty answer):
  GET  /                              the page (scripts/Dev/studio_panel/web/index.html)
  GET  /web/<file>                    a file of scripts/Dev/studio_panel/web/
  GET  /api/ping                      {"ok": true, "pid": int, "boot": float}
  GET  /api/state                     readers.snapshot() + {"jobs": [Job], "queue": [job id in start order]}
  GET  /api/events                    Server-Sent Events `event: <topic>\\ndata: <Event JSON>\\n\\n`, `: keepalive`
                                      every 15 s; a client gets every Event from its connect on
  GET  /api/view/<name>?<k>=<v>&...   readers.view(name, query), name in VIEWS
  GET  /api/file?path=<absolute>      bytes of a file readers.file_allowed() admits; Content-Type from the suffix
  GET  /api/jobs                      [Job], newest first
  GET  /api/jobs/<id>                 Job
  GET  /api/jobs/<id>/log?from=<byte> {"from": int, "to": int, "text": str, "done": bool} - out.log from that byte
  POST /api/jobs                      {"kind", "params": {...}, "after": job id | "", "by": BY, "agent": str}
                                      -> {"job": Job} | 409 {"refused": reason} (validate() or the hook chain)
  POST /api/jobs/<id>/cancel          -> {"job": Job}; the job's process tree stops by its PID, never by image name
  POST /api/jobs/resume               -> {"resumed": [job id]}: `held` jobs (queued when the machine went down) requeue
  POST /api/seen                      {"kind": "report" | "feed", "key": str} -> {"ok": true}
"""
import os
import re
import shlex
import sys
from typing import Protocol, TypedDict

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))).replace("\\", "/")
TOOLS = REPO + "/.claude/tools"
sys.path.insert(0, TOOLS)
import limits  # noqa: E402
import play_scenario as scn_words  # noqa: E402  the scenario keywords have one home: play_scenario.py (THEN, GIVEN, CAPTURE)

# ---- 1. who asks ----------------------------------------------------------------------------------------------------
BY = ("page", "cli")  # the page's buttons; scripts/Dev/oasis.py (the lead, an agent; `agent` names the agent id)

# ---- 2. job kinds ---------------------------------------------------------------------------------------------------
# GPU: one at a time on the machine - starts only when gpu_holder() is None, builds_running() is empty and no other
# panel GPU job runs (play_scenario's lock stays the last guard under it). BUILD: starts when no GPU job of the panel
# runs; build_gate.py decides the rest (count, tree, agents). CPU: starts at once after the hook chain allowed it.
CLASSES = ("GPU", "BUILD", "CPU")
KINDS = {
    "scenario":     {"cls": "GPU",   "need": ("tree", "scn"), "may": ("view",),
                     "runs": "play_scenario.py TREE SCN (with `view`: the derived scenario, see derived_scenario)"},
    "capture":      {"cls": "GPU",   "need": ("tree", "scn", "frames", "scene", "region"), "may": (),
                     "runs": "play_scenario.py TREE <derived SCN with `Захват N SCENE X0 Y0 X1 Y1`>"},
    "passdiff":     {"cls": "GPU",   "need": ("capture", "fa", "fb", "region", "out"), "may": ("grep",),
                     "runs": "ngfx.py passdiff CAPTURE FA FB --region X0 Y0 X1 Y1 --out FILE"},
    "open_capture": {"cls": "GPU",   "need": ("capture",), "may": (),
                     "runs": "ngfx-ui.exe CAPTURE (Nsight Graphics replays it on the GPU while open)"},
    "burst":        {"cls": "GPU",   "need": ("tree", "out", "modes"), "may": ("route", "scene", "count"),
                     "runs": "scripts/Dev/route_burst.py TREE OUT MODES (the tree's Runtime along a saved camera route)"},
    "ratchet":      {"cls": "GPU",   "need": ("tree",), "may": (),
                     "runs": "studio.py ratchet TREE"},
    "build":        {"cls": "BUILD", "need": ("tree", "log", "why"), "may": (),
                     "runs": "BUILD_WHY=WHY bash build_land.sh TREE LOG"},
    "triage":       {"cls": "CPU",   "need": ("run", "ref"), "may": (),
                     "runs": "scripts/Dev/frames_triage.py RUN REF"},
}
AGENT_KINDS = ("scenario", "capture", "passdiff", "triage", "burst")  # what an agent may submit; build, ratchet, the Nsight
#                                                              window and the board are the lead's (A refuses the rest)
PANEL_JOB_KEY = "panel_job"  # the hook payload key the server adds; a Claude Code payload never carries it

_FRACTION = r"(?:0|1|0?\.\d+)"
_REGION = re.compile(rf"^\s*{_FRACTION}(?:\s+{_FRACTION}){{3}}\s*$")


def scenario_path(params):
    scn = params["scn"]
    return (scn if os.path.isabs(scn) else os.path.join(params["tree"], scn)).replace("\\", "/")


def validate(kind, params, by="cli", agent=""):
    """None when the job may be queued, else the reason. Checks shape and who asks; the guards judge the action."""
    spec = KINDS.get(kind)
    if not spec:
        return f"unknown kind {kind!r}; kinds: {', '.join(KINDS)}"
    if by not in BY:
        return f"unknown requester {by!r}; one of {', '.join(BY)}"
    if agent and kind not in AGENT_KINDS:
        return f"{kind} is the lead's; an agent submits {', '.join(AGENT_KINDS)}"
    params = params or {}
    lost = [k for k in spec["need"] if str(params.get(k, "")).strip() == ""]
    if lost:
        return f"{kind}: missing {', '.join(lost)}"
    extra = [k for k in params if k not in spec["need"] + spec["may"]]
    if extra:
        return f"{kind}: unknown parameter(s) {', '.join(extra)}"
    if "tree" in params and not os.path.isdir(params["tree"]):
        return f"{kind}: no tree {params['tree']}"
    if "scn" in params and not os.path.isfile(scenario_path(params)):
        return f"{kind}: no scenario {scenario_path(params)}"
    if "region" in params and not _REGION.match(str(params["region"])):
        return f"{kind}: region is four fractions `X0 Y0 X1 Y1`, got {params['region']!r}"
    if kind == "capture" and not (str(params["frames"]).isdigit() and int(params["frames"]) >= 2):
        return "capture: frames is an integer >= 2 (passdiff compares two)"
    if kind == "passdiff" and not (str(params["fa"]).isdigit() and str(params["fb"]).isdigit()):
        return "passdiff: fa and fb are frame numbers of the capture"
    for k in ("capture", "run", "ref"):
        if k in params and not os.path.exists(params[k]):
            return f"{kind}: {k} {params[k]} does not exist"
    return None


def derived_scenario(lines, view="", capture=""):
    """The text of a scenario run with a view mode or a Nsight capture: the scenario's own lines, plus
    `Дано run View "View mode: <view>"` before its first Тогда/Then line (DesertCtl's own command), or
    `Захват <capture>` at its end (play_scenario.py's CAPTURE word). Saved by the server as <job dir>/<CODE>.scn,
    same file name, so the run lands in the scenario's own scratch folder and its scenario.scn copy shows the line."""
    out = list(lines)
    if view:
        at = next((i for i, l in enumerate(out) if l.strip().split(" ")[0].lower() in scn_words.THEN), len(out))
        out.insert(at, f'Дано run View "View mode: {view}"')
    if capture:
        out.append(f"Захват {capture}")
    return "\n".join(out) + "\n"


class Command(TypedDict):
    argv: list   # what the job process starts (list form, no shell)
    env: dict    # variables added to the server's environment
    cwd: str
    shell: str   # the same action as ONE shell line - what the hook chain judges (tool_input.command)
    scn_text: str  # a derived scenario to write before the start (scenario with view, capture), else ""


def command_of(kind, params, job_dir):
    """The ONE mapping from an action to its guarded entry point. Call validate() first."""
    p = dict(params or {})
    py = [sys.executable, "-u"]
    env = {"PYTHONUNBUFFERED": "1", "PYTHONIOENCODING": "utf-8"}
    scn_text = ""
    if kind in ("scenario", "capture"):
        scn = scenario_path(p)
        if kind == "capture" or p.get("view"):
            with open(scn, encoding="utf-8") as f:
                lines = f.read().splitlines()
            cap = f"{int(p['frames'])} {p['scene']} {' '.join(str(p['region']).split())}" if kind == "capture" else ""
            scn_text = derived_scenario(lines, view=p.get("view", ""), capture=cap)
            scn = f"{job_dir}/{os.path.basename(scn)}".replace("\\", "/")
        argv, cwd = py + [f"{TOOLS}/play_scenario.py", p["tree"], scn], p["tree"]
    elif kind == "passdiff":
        argv = py + [f"{TOOLS}/ngfx.py", "passdiff", p["capture"], str(p["fa"]), str(p["fb"]),
                     "--region", *str(p["region"]).split(), "--out", p["out"]]
        if p.get("grep"):
            argv += ["--grep", str(p["grep"])]
        cwd = REPO
    elif kind == "open_capture":
        argv, cwd = [f"{limits.NSIGHT_HOST}/ngfx-ui.exe", p["capture"]], os.path.dirname(p["capture"])
    elif kind == "burst":
        argv, cwd = py + [f"{REPO}/scripts/Dev/route_burst.py", p["tree"], p["out"], str(p["modes"])], p["tree"]
        for key in ("route", "scene", "count"):
            if p.get(key):
                argv += [f"--{key}", str(p[key])]
    elif kind == "ratchet":
        argv, cwd = py + [f"{TOOLS}/studio.py", "ratchet", p["tree"]], p["tree"]
    elif kind == "build":
        argv, cwd = ["bash", f"{TOOLS}/build_land.sh", p["tree"], p["log"]], p["tree"]
        env["BUILD_WHY"] = str(p["why"])
    elif kind == "triage":
        argv, cwd = py + [f"{REPO}/scripts/Dev/frames_triage.py", p["run"], p["ref"]], REPO
    else:
        raise ValueError(f"unknown kind {kind!r}")  # unreachable after validate(): a programming error
    shell = shlex.join(["python" if a == sys.executable else a for a in argv if a != "-u"])
    if kind == "build":
        shell = f"BUILD_WHY={shlex.quote(str(p['why']))} " + shell  # build_gate.py reads BUILD_WHY from the line
    return {"argv": argv, "env": env, "cwd": cwd, "shell": shell, "scn_text": scn_text}


def hook_payload(shell, job_id, cwd):
    """The PreToolUse payload the server feeds to every Bash hook of .claude/settings.json before a job starts - the JSON Claude Code feeds them for the lead's own Bash call, plus PANEL_JOB_KEY.
    A hook's `permissionDecision: deny` (or exit code 2) = the job is `refused` with the hook's reason."""
    return {"hook_event_name": "PreToolUse", "tool_name": "Bash", "tool_input": {"command": shell},
            "cwd": cwd, PANEL_JOB_KEY: job_id}


# ---- 4. records -----------------------------------------------------------------------------------------------------
# queued  in line;  held  was queued when the server or the machine stopped - waits for resume;  waiting  its turn
# came, its class resource is busy (`wait` says by what);  running  its process is alive;  done  rc 0;  failed  rc != 0;
# refused  validate() or a hook said no (`reason`);  cancelled  stopped on request;  lost  was running when the machine
# rebooted or its process vanished without an rc file
JOB_STATES = ("queued", "held", "waiting", "running", "done", "failed", "refused", "cancelled", "lost")
TERMINAL = ("done", "failed", "refused", "cancelled", "lost")


class Job(TypedDict):
    id: str          # "j<yymmdd>-<HHMMSS>-<n>"
    kind: str
    params: dict
    cls: str         # CLASSES
    by: str          # BY
    agent: str       # the agent id that asked through the CLI, "" for the lead and the page
    after: str       # a job id that must end `done` first, or ""
    state: str       # JOB_STATES
    wait: str        # while `waiting`: "Editor.exe alive", "lock pid 123", "build S:/wt/LAND-X", "job j..."
    reason: str      # refused / failed / lost: one line
    t_submit: float
    t_start: float   # 0 until running
    t_end: float     # 0 until terminal
    rc: int          # -1 until terminal
    pid: int         # the job process (studio_panel/job_proc.py), 0 until running
    boot: float      # the machine's boot epoch at start: another boot = the process is gone
    dir: str         # limits.PANEL_HOME/jobs/<id> (argv.json, out.log, rc, the derived scenario)
    run_dir: str     # a scenario job's run folder (the newest SCRATCH/<CODE>/frames/scn-* made after t_start), else ""
    dialog: str      # the title of a warning window of this job's GPU program, else ""


# Event topics. `job`: data = Job; `window`: data = Window; the rest carry what readers.poll() found changed (B names
# the fields, C draws them; the CLI reads only `job`).
TOPICS = ("job", "gpu", "build", "run", "frame", "agent", "pipeline", "board", "disk", "window", "bsod", "report",
          "deny", "feed", "profile")


class Event(TypedDict):
    topic: str
    t: float
    data: dict


class Window(TypedDict):
    pid: int
    process: str     # image name of the window's process
    title: str
    cls: str         # Win32 class; "#32770" = a standard dialog box
    dialog: bool     # a modal warning that stalls a run: a #32770 window of any process, or a second titled window of
    #                  a GPU program (guard_shell.GPU_PROGRAMS)


# ---- 5. progress, from what the tools write today -------------------------------------------------------------------
def run_progress(run_dir):
    """A scenario run folder (play_scenario.py:224-233 makes it, copies scenario.scn, frames <frame>.png appear as
    shot, result.txt at the end) -> {"steps": [frame names in scenario order], "shot": [frames present], "n": int,
    "m": int, "last": frame name | "", "verdict": "PASS" | "FAIL" | "", "result": first line | ""}."""
    out = {"steps": [], "shot": [], "n": 0, "m": 0, "last": "", "verdict": "", "result": ""}
    try:
        with open(os.path.join(run_dir, "scenario.scn"), encoding="utf-8") as f:
            lines = f.read().splitlines()
        names = set(os.listdir(run_dir))
    except OSError:
        return out
    for line in lines:
        words = line.strip().split()
        if len(words) >= 2 and words[0].lower() in scn_words.THEN:
            out["steps"].append(words[1])
    out["shot"] = [s for s in out["steps"] if f"{s}.png" in names]
    out["n"], out["m"] = len(out["shot"]), len(out["steps"])
    out["last"] = out["shot"][-1] if out["shot"] else ""
    if "result.txt" in names:
        with open(os.path.join(run_dir, "result.txt"), encoding="utf-8", errors="replace") as f:
            first = f.readline().strip()
        out["result"], out["verdict"] = first, first.split(" ")[0] if first.split(" ")[0] in ("PASS", "FAIL") else ""
    return out


# The build log (build_win.sh / BuildWindows.bat / ninja write it today):
BUILD_PHASE = re.compile(r"^--- (Configuring|Building)\b")
BUILD_COUNTER = re.compile(r"^\[(\d+)/(\d+)\] ")
BUILD_ERROR = re.compile(r"^FAILED:|\berror (?:C|LNK)\d+|: error\b")
BUILD_DONE = re.compile(r"^build rc=(-?\d+) errors=(\d+)")


def parse_build_log(text):
    """A build log (or its tail) -> {"phase": "configure"|"build"|"done"|"", "n", "m", "errors": [line], "rc": int|None}."""
    out = {"phase": "", "n": 0, "m": 0, "errors": [], "rc": None}
    for line in (text or "").splitlines():
        m = BUILD_PHASE.match(line)
        if m:
            out["phase"] = "configure" if m.group(1) == "Configuring" else "build"
        m = BUILD_COUNTER.match(line)
        if m:
            out["n"], out["m"] = int(m.group(1)), int(m.group(2))
        if BUILD_ERROR.search(line):
            out["errors"].append(line.strip()[:300])
        m = BUILD_DONE.match(line)
        if m:
            out["phase"], out["rc"] = "done", int(m.group(1))
    return out


# ---- 6. machine facts (one reading for the scheduler and the page) --------------------------------------------------
def gpu_holder():
    """None when the GPU is free for the next GPU job, else {"lock_pid": int, "programs": [image]}: play_scenario's
    lock (limits.GPU_LOCK) and guard_shell.gpu_programs_running() - the same two facts play_scenario.py waits on."""
    from guard_shell import gpu_programs_running
    pid = 0
    if os.path.exists(limits.GPU_LOCK):
        try:
            with open(limits.GPU_LOCK, encoding="utf-8") as f:
                pid = int(f.read().strip() or 0)
        except (OSError, ValueError):
            pid = -1  # the lock is being written this instant: held
    if pid > 0:
        from guard_shell import process_names
        if pid not in process_names():
            pid = 0  # play_scenario's own rule: a lock whose pid is dead (a BSOD mid-run, 12-15) holds nothing
    programs = gpu_programs_running()
    return None if not pid and not programs else {"lock_pid": pid, "programs": programs}


def builds_running():
    """The ledger rows of builds running now - build_gate.py's ledger() and state_of(), its own rule."""
    import build_gate
    return [r for r in build_gate.ledger()[-6:] if build_gate.state_of(r) == "running"]


# ---- 7. views and the readers ---------------------------------------------------------------------------------------
VIEWS = {  # name -> the owner's question it answers; query keys in ()
    "now":       "what runs this second: GPU holder and its run n/m, build n/m, queue, live agents, disks, dialogs, BSOD",
    "feed":      "what happened since the owner last looked: events.csv, job ends, guard denies, new reports (since)",
    "scenarios": "every Scenarios/**/*.scn with its last run: verdict, red thresholds got/need, frames (filter)",
    "run":       "one run folder: progress, frames in shot order with their reference, result.txt, log tail (dir)",
    "pipeline":  "features in flight: stage chain, packages, reviews, topic tries of limits.TOPIC_TRIES (code)",
    "agents":    "live and recent agents: code, type, calls, last tool call, final report (id)",
    "board":     "the Notion mirror: cards by status, the queued updates and the oldest one's age (status)",
    "build":     "running and recent builds: why, phase, n/m, errors, minutes (log)",
    "debug":     "captures, passdiff files with their header and `first:` line, knock-out runs beside their base (code)",
    "profile":   "per scenario code over runs: GPU/CPU ms per system and pass, frame ms, memory vs budget, boot (code)",
    "machine":   "disks, BSODs beside the job that ran, GPU lock history, scratch size per code, PresentMon files",
}


class Readers(Protocol):
    """scripts/Dev/studio_panel/readers.py (package B) as module-level functions; the server (A) calls only these."""

    def snapshot(self) -> dict:
        """The `now` view + {"windows": [Window], "alerts": [str]}; the server adds "jobs" and "queue"."""

    def view(self, name: str, query: dict) -> dict:
        """One of VIEWS; an unknown name or a bad query -> {"refused": reason}, never an exception."""

    def poll(self) -> list:
        """[Event] changed since the previous call; the server's one watcher thread calls it every limits.PANEL_POLL_S.
        Reads only what changed (mtime/size keys), never a whole tree per tick."""

    def file_allowed(self, path: str) -> bool:
        """True only for a file under limits.SCRATCH, limits.STUDIO_HOME, limits.AFTMP, or the Scenarios/ and
        Crashes/ folders of limits.LAND_TREE or a tree under limits.WORKTREE_ROOT."""

    def note_job(self, job: dict) -> None:
        """Every job change (the machine view puts a BSOD beside the job that ran at its minute)."""
