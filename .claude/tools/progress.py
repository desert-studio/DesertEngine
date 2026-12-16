"""Progress record of one long wrapper step (STUDIO-PANEL-UX, owner 12-16). Lands as .claude/tools/progress.py.

ONE writer per record (the process that opened it); readers (the panel, build_gate, the lead) only read. A record is a
JSON file limits.PROGRESS_DIR/<id>.json replaced atomically (os.replace) on every change, so a reader never sees half a
record. A child process finds its parent through the environment: Record exports PARENT_ENV while it is open, so
build_land.sh under land_batch.py, play_scenario.py under `studio.py ratchet` link up with no argument. An Oasis job
exports JOB_ENV (studio_panel/api.command_of), so the page joins a job to the work it started.

Readers derive, never store: "lost" (writer gone, record not ended), the stall, the ETA, the chain tree.
Time: t_* are wall seconds (time.time) for the page; awake_* are seconds the PC was awake (awake_s), so a deadline or an
elapsed time never counts a sleep (12-15 23:53-08:08: a 2700 s wall deadline turned a 29701 s sleep into a HANG red).

Writers: land_batch.py (kind land), build_land.sh via the CLI (kind build), studio.py ratchet (kind ratchet),
play_scenario.py (kind scenario). Nothing else writes a record.
"""
import ctypes
import json
import os
import sys
import time
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import limits  # noqa: E402

V = 1
PARENT_ENV = "DESERT_PROGRESS_PARENT"   # the id of the record of the process that started this one
JOB_ENV = "DESERT_PROGRESS_JOB"         # the Oasis job id that started this chain ("" outside Oasis)
KINDS = {"land": "Посадка", "build": "Сборка", "ratchet": "Ратчет", "scenario": "Прогон"}
STATES = ("running", "waiting", "done", "failed")    # the readers add "lost"
STEP_LABELS = {  # land steps, in order; the page draws them as a stepper
    "merge": "Слияние", "build": "Сборка", "built": "Отметка сборки", "ratchet": "Ратчет", "accept": "Приёмка",
    "land": "Посадка",
}
FIELDS = ("id", "v", "kind", "title", "pid", "boot", "parent", "job", "tree", "log", "run_dir", "state", "wait", "rc",
          "reason", "t_start", "t_end", "t_beat", "awake_start", "awake_beat", "steps", "items", "k", "n", "item",
          "t_item", "awake_item", "done", "line", "line_k", "line_n")


def root():
    return limits.PROGRESS_DIR


def awake_s():
    """Seconds the PC was awake since boot. Windows: QueryUnbiasedInterruptTime (100 ns, excludes sleep; 0.34 us a
    call); time.monotonic there is GetTickCount64 and INCLUDES sleep (12-16: 38019 s vs 8318 s). macOS: time.monotonic
    (mach_absolute_time) excludes sleep already."""
    if os.name == "nt":
        t = ctypes.c_ulonglong(0)
        ctypes.windll.kernel32.QueryUnbiasedInterruptTime(ctypes.byref(t))
        return t.value / 1e7
    return time.monotonic()


def boot_epoch():
    """Wall time of the boot in whole seconds: a record whose boot differs from now's was cut by a reboot."""
    if os.name == "nt":
        ctypes.windll.kernel32.GetTickCount64.restype = ctypes.c_ulonglong
        return int(time.time() - ctypes.windll.kernel32.GetTickCount64() / 1000.0)
    import subprocess
    out = subprocess.run(["sysctl", "-n", "kern.boottime"], capture_output=True, text=True).stdout  # { sec = N, ...
    return int(out.split("sec =")[1].split(",")[0]) if "sec =" in out else 0


def _path(rid):
    return os.path.join(root(), rid + ".json")


def _write(rec):
    os.makedirs(root(), exist_ok=True)
    tmp = _path(rec["id"]) + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(rec, f, ensure_ascii=False)
    os.replace(tmp, _path(rec["id"]))


def _prune(now):
    try:
        names = os.listdir(root())
    except OSError:
        return
    for name in names:
        if not name.endswith(".json"):
            continue
        rec = load(name[:-5])
        if rec and rec.get("t_end") and now - rec["t_end"] > limits.PROGRESS_KEEP_H * 3600:
            try:
                os.remove(_path(rec["id"]))
            except OSError:
                pass


class Record:
    """with Record("ratchet", "ratchet LAND-FLICKER", tree=..., n=62) as r: ...  - opens, beats, ends.
    __exit__ ends the record failed with the exception's text when the block raised, else done (unless end() ran)."""

    def __init__(self, kind, title, *, tree="", log="", run_dir="", n=0, pid=0, parent=None, job=None):
        assert kind in KINDS, kind
        now, awake = time.time(), awake_s()
        self.rec = {
            "id": time.strftime("%m%d-%H%M%S-") + kind + "-" + uuid.uuid4().hex[:6], "v": V, "kind": kind,
            "title": title, "pid": pid or os.getpid(), "boot": boot_epoch(),
            "parent": os.environ.get(PARENT_ENV, "") if parent is None else parent,
            "job": os.environ.get(JOB_ENV, "") if job is None else job,
            "tree": tree.replace("\\", "/"), "log": log.replace("\\", "/"), "run_dir": run_dir.replace("\\", "/"),
            "state": "running", "wait": "", "rc": None, "reason": "",
            "t_start": now, "t_end": 0.0, "t_beat": now, "awake_start": awake, "awake_beat": awake,
            "steps": [], "items": [], "k": 0, "n": n, "item": "", "t_item": 0.0, "awake_item": 0.0, "done": [],
            "line": "", "line_k": 0, "line_n": 0,
        }
        self._prev_parent = None

    @property
    def id(self):
        return self.rec["id"]

    # -- life ---------------------------------------------------------------------------------------------------
    def __enter__(self):
        _prune(time.time())
        _write(self.rec)
        self._prev_parent = os.environ.get(PARENT_ENV)
        os.environ[PARENT_ENV] = self.id
        return self

    def __exit__(self, et, ev, tb):
        if self._prev_parent is None:
            os.environ.pop(PARENT_ENV, None)
        else:
            os.environ[PARENT_ENV] = self._prev_parent
        if not self.rec["t_end"]:
            self.end("failed" if et else "done", rc=1 if et else 0, reason=f"{et.__name__}: {ev}" if et else "")
        return False

    def beat(self):
        """A sign of life with no news (a wait loop, a poll of DesertCtl)."""
        self.rec["t_beat"], self.rec["awake_beat"] = time.time(), awake_s()
        _write(self.rec)

    def set(self, **fields):
        """tree, log, run_dir, n, title - facts learnt after the open (play_scenario learns run_dir after the lock)."""
        for key, value in fields.items():
            assert key in ("tree", "log", "run_dir", "n", "title"), key
            self.rec[key] = value.replace("\\", "/") if isinstance(value, str) else value
        self.beat()

    # -- a chain of steps (land) -------------------------------------------------------------------------------
    def step(self, name, state="running"):
        """Opens step `name` (ending the open one done) or sets its state: running, done, failed."""
        assert name in STEP_LABELS and state in ("running", "done", "failed"), (name, state)
        now = time.time()
        steps = self.rec["steps"]
        if steps and steps[-1]["name"] != name and steps[-1]["state"] == "running":
            steps[-1].update(state="done", t_end=now)
        if not steps or steps[-1]["name"] != name:
            steps.append({"name": name, "label": STEP_LABELS[name], "state": "running", "t_start": now, "t_end": 0.0})
        if state != "running":
            steps[-1].update(state=state, t_end=now)
        self.rec["state"], self.rec["wait"] = "running", ""
        self.beat()

    # -- items (ratchet: scenarios) ----------------------------------------------------------------------------
    def plan(self, items):
        """The whole list of items, in run order (the page shows K of N and what is left)."""
        self.rec["items"], self.rec["n"] = list(items), len(items)
        self.beat()

    def item(self, k, item):
        """Item k (1-based) of n starts."""
        self.rec.update(k=k, item=item, t_item=time.time(), awake_item=awake_s(), state="running", wait="")
        self.beat()

    def item_done(self, item, verdict, seconds, slept_s=0.0):
        """verdict: the first word PASS/FAIL/HANG/СОН + the rest of the line; seconds awake; slept_s inside it."""
        self.rec["done"].append({"item": item, "verdict": verdict[:300], "s": round(seconds, 1),
                                 "slept_s": round(slept_s, 1), "t": time.time()})
        self.rec["item"] = ""
        self.beat()

    # -- a scenario's step line ---------------------------------------------------------------------------------
    def line(self, k, n, text):
        """Step k of n of the .scn is playing: `text` is the line as written (the page prints it shortened)."""
        self.rec.update(line=text[:200], line_k=k, line_n=n, state="running", wait="")
        self.beat()

    def wait(self, why):
        """Waiting on someone else (the GPU lock, a build, the editor start): state waiting, `why` in Russian."""
        self.rec.update(state="waiting", wait=why[:200])
        self.beat()

    def end(self, state, rc=0, reason=""):
        assert state in ("done", "failed"), state
        now = time.time()
        steps = self.rec["steps"]
        if steps and steps[-1]["state"] == "running":
            steps[-1].update(state=state, t_end=now)
        self.rec.update(state=state, rc=rc, reason=reason[:500], t_end=now, wait="")
        self.beat()


# ---- readers -----------------------------------------------------------------------------------------------------
def load(rid):
    try:
        with open(_path(rid), encoding="utf-8") as f:
            rec = json.load(f)
    except (OSError, ValueError):
        return None
    return rec if rec.get("v") == V else None


def load_all():
    """Every record, oldest start first."""
    try:
        names = [n[:-5] for n in os.listdir(root()) if n.endswith(".json")]
    except OSError:
        return []
    recs = [r for r in (load(n) for n in names) if r]
    return sorted(recs, key=lambda r: r["t_start"])


def _pid_alive(pid):
    if pid <= 0:
        return False
    if os.name == "nt":
        k32 = ctypes.windll.kernel32
        h = k32.OpenProcess(0x1000, False, pid)                      # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            return False
        code = ctypes.c_ulong(0)
        ok = k32.GetExitCodeProcess(h, ctypes.byref(code))
        k32.CloseHandle(h)
        return bool(ok) and code.value == 259                        # STILL_ACTIVE
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    return True


def alive(rec):
    """Not ended, written in this boot (within 2 s of rounding), and its writer still runs."""
    return (not rec.get("t_end") and abs(int(rec.get("boot") or 0) - boot_epoch()) <= 2
            and _pid_alive(int(rec.get("pid") or 0)))


def state_of(rec):
    """The record's state with "lost" derived: not ended and its writer gone."""
    if rec.get("t_end"):
        return rec["state"]
    return rec["state"] if alive(rec) else "lost"


def running(kind):
    return [r for r in load_all() if r["kind"] == kind and alive(r)]


def by_pid(pid):
    """The newest live record written by process `pid`, or None."""
    live = [r for r in load_all() if int(r.get("pid") or 0) == pid and alive(r)]
    return live[-1] if live else None


# ---- CLI for shell writers (build_land.sh) -------------------------------------------------------------------------
def _cli(argv):
    """progress.py open KIND TITLE [--tree T] [--log L] [--pid P]  -> prints the id; the record's writer is pid P
    progress.py beat ID                                              -> a sign of life
    progress.py end ID RC                                            -> done when RC is 0, else failed"""
    if len(argv) >= 3 and argv[0] == "open":
        opts = dict(zip(argv[3::2], argv[4::2]))
        rec = Record(argv[1], argv[2], tree=opts.get("--tree", ""), log=opts.get("--log", ""),
                     pid=int(opts.get("--pid", "0")) or os.getppid())
        _prune(time.time())
        _write(rec.rec)
        print(rec.id)
        return 0
    if len(argv) in (2, 3) and argv[0] in ("beat", "end"):
        rec = load(argv[1])
        if rec is None:
            print(f"progress: no record {argv[1]}", file=sys.stderr)
            return 2
        now = time.time()
        rec.update(t_beat=now, awake_beat=awake_s())
        if argv[0] == "end":
            rc = int(argv[2]) if len(argv) == 3 else 1
            rec.update(state="done" if rc == 0 else "failed", rc=rc, t_end=now, wait="")
        _write(rec)
        return 0
    print(_cli.__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(_cli(sys.argv[1:]))
