#!/usr/bin/env python3
"""studio_panel.jobs - the panel's job queue (design STUDIO-PANEL, D3 and D4).

Event sourcing: <home>/jobs.jsonl (home = limits.PANEL_HOME for the machine's server) is an append-only journal - `{"op": "submit", "job": Job}` and
`{"op": "state", "id": ..., "set": {fields}}`, each line fsynced before anybody hears of the change - and the queue is
the fold of that journal at the server's start (a WAL). At the start a `running` job of another boot epoch, or whose
process is gone without an rc file, is `lost`; a `queued` / `waiting` one is `held` until somebody resumes it (three
BSODs on 12-15 erased who waited: nothing restarts by itself after a fall). The fold keeps limits.PANEL_JOBS_KEEP
finished jobs; an older one goes with its directory.

Producer-consumer: one FIFO per resource class of api.CLASSES. GPU: the head starts when no panel GPU or build job
runs, api.gpu_holder() is None and api.builds_running() is empty; BUILD: the head starts when no panel GPU job runs;
CPU: every job starts at once. A job with `after` waits for that job to end `done`. While the head cannot start it is
`waiting` with the reason in Job.wait; the jobs behind it stay `queued`. Before a job starts, the PreToolUse hook
chain judges its shell line (hooks.py); then job_proc.py runs it as a process of its own.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # the panel's modules import each other flat
import api  # noqa: E402
import hooks  # noqa: E402
import job_proc  # noqa: E402
import limits  # noqa: E402  (api.py put .claude/tools on sys.path)

JOURNAL = "jobs.jsonl"
BOOT_SLACK_S = 10  # two readings of one boot epoch (now - uptime) differ by clock adjustments and the read instant
PID_SLACK_S = 30   # a job's process is created within this of its t_start; an older process on that pid is not it
_RUN_NAME = re.compile(r"scn-(\d{4})-(\d{6})")  # play_scenario.py's run folder: scn-MMDD-HHMMSS (local time)


# ---- the machine ----------------------------------------------------------------------------------------------------
def boot_epoch():
    """The time the machine booted (seconds since the epoch): another value = every older process is gone."""
    if os.name == "nt":
        import ctypes
        tick = ctypes.windll.kernel32.GetTickCount64
        tick.restype = ctypes.c_uint64
        return time.time() - tick() / 1000.0
    if sys.platform == "darwin":
        out = subprocess.run(["sysctl", "-n", "kern.boottime"], capture_output=True, text=True).stdout
        m = re.search(r"sec = (\d+)", out)
        if not m:
            raise OSError(f"sysctl kern.boottime answered {out!r}")
        return float(m.group(1))
    with open("/proc/uptime", encoding="ascii") as f:
        return time.time() - float(f.read().split()[0])


_K32 = []


def _kernel32():
    """kernel32 with the signatures process_alive uses, made once."""
    if not _K32:
        import ctypes
        from ctypes import wintypes
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.OpenProcess.restype = wintypes.HANDLE
        k.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
        k.GetExitCodeProcess.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
        k.GetProcessTimes.argtypes = (wintypes.HANDLE,) + (ctypes.POINTER(wintypes.FILETIME),) * 4
        k.CloseHandle.argtypes = (wintypes.HANDLE,)
        _K32.extend((k, wintypes))
    return _K32


def process_alive(pid, t_start):
    """True when `pid` is alive and is the job's own process (created near t_start, not a reused pid)."""
    if pid <= 0:
        return False
    if os.name != "nt":
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        except PermissionError:
            return True
        return True
    k, wintypes = _kernel32()
    h = k.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not h:
        return False
    try:
        import ctypes
        code = wintypes.DWORD()
        if not k.GetExitCodeProcess(h, ctypes.byref(code)) or code.value != 259:  # STILL_ACTIVE
            return False
        times = [wintypes.FILETIME() for _ in range(4)]
        if not k.GetProcessTimes(h, *(ctypes.byref(t) for t in times)):
            return False
        created = ((times[0].dwHighDateTime << 32) | times[0].dwLowDateTime) / 1e7 - 11644473600.0
        return abs(created - t_start) < PID_SLACK_S
    finally:
        k.CloseHandle(h)


def stop_tree(pid):
    """Stops a job's process tree by its PID - never by image name. None, or why it did not stop."""
    if os.name == "nt":
        r = subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"], capture_output=True, text=True,
                           errors="replace")
        return None if r.returncode == 0 else (r.stdout + r.stderr).strip()[:300]
    import signal
    try:
        os.killpg(pid, signal.SIGTERM)  # job_proc leads its own session (start_new_session)
    except OSError as e:
        return str(e)
    return None


def read_rc(job_dir):
    try:
        with open(os.path.join(job_dir, job_proc.RC), encoding="utf-8") as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return None


def last_line(path):
    try:
        with open(path, "rb") as f:
            f.seek(max(0, os.path.getsize(path) - 4096))
            lines = [l for l in f.read().decode("utf-8", "replace").splitlines() if l.strip()]
    except OSError:
        return ""
    lines = [l for l in lines if not l.startswith("job_proc: rc ")]
    return lines[-1].strip()[:300] if lines else ""


def find_run_dir(job):
    """The newest SCRATCH/<CODE>/frames/scn-* folder made since the job started, else ""."""
    code = os.path.splitext(os.path.basename(api.scenario_path(job["params"])))[0]
    frames = f"{limits.SCRATCH}/{code}/frames".replace("\\", "/")
    try:
        names = os.listdir(frames)
    except OSError:
        return ""
    now, best = time.time(), ""
    for name in names:
        m = _RUN_NAME.fullmatch(name)
        if not m:
            continue
        year = time.localtime(now).tm_year
        made = time.mktime(time.strptime(f"{year}{m.group(1)}{m.group(2)}", "%Y%m%d%H%M%S"))
        if made > now + 86400:  # a December folder read in January
            made = time.mktime(time.strptime(f"{year - 1}{m.group(1)}{m.group(2)}", "%Y%m%d%H%M%S"))
        if made + 1 > job["t_start"] and name > os.path.basename(best):  # the name is truncated to the second
            best = f"{frames}/{name}"
    return best


# ---- the journal ----------------------------------------------------------------------------------------------------
class Journal:
    def __init__(self, path):
        self.path = path

    def append(self, rec):
        line = json.dumps(rec, ensure_ascii=False) + "\n"
        with open(self.path, "a", encoding="utf-8") as f:
            f.write(line)
            f.flush()
            os.fsync(f.fileno())

    def fold(self):
        """{id: Job} in submit order."""
        jobs = {}
        try:
            f = open(self.path, encoding="utf-8", errors="replace")
        except FileNotFoundError:
            return jobs
        with f:
            for n, line in enumerate(f, 1):
                line = line.strip()
                if not line:
                    continue
                try:
                    rec = json.loads(line)
                except ValueError:
                    # a line torn by a fall mid-write: fsync covers whole lines, so only the change it carried is gone
                    print(f"[panel] {self.path}:{n}: torn journal line skipped: {line[:160]}", file=sys.stderr,
                          flush=True)
                    continue
                if rec.get("op") == "submit":
                    jobs[rec["job"]["id"]] = rec["job"]
                elif rec.get("op") == "state" and rec.get("id") in jobs:
                    jobs[rec["id"]].update(rec["set"])
        return jobs

    def rewrite(self, jobs):
        """The journal compacted to one submit line per job (the fold of the old one), replaced atomically."""
        tmp = self.path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            for job in jobs:
                f.write(json.dumps({"op": "submit", "job": job}, ensure_ascii=False) + "\n")
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, self.path)


# ---- the queue ------------------------------------------------------------------------------------------------------
class Queue:
    """The one queue of the machine. `notify(job)` hears every change after it is in the journal."""

    def __init__(self, notify, home):
        self.home = home
        os.makedirs(f"{self.home}/jobs", exist_ok=True)
        self.journal = Journal(f"{self.home}/{JOURNAL}")
        self.boot = boot_epoch()
        self._notify = notify
        self._lock = threading.RLock()   # the jobs and the journal
        self._sched = threading.Lock()   # one scheduling pass at a time (a pass runs hooks outside _lock)
        self._seq = 0
        self.jobs = self.journal.fold()
        with self._lock:
            self._recover()
            self._trim(always=True)

    # -- records
    def _set(self, job, **fields):
        job.update(fields)
        self.journal.append({"op": "state", "id": job["id"], "set": fields})
        self._notify(dict(job))
        if job["state"] in api.TERMINAL:
            self._trim()

    def _end(self, job, state, reason="", rc=-1):
        self._set(job, state=state, reason=reason, rc=rc, wait="", t_end=time.time())

    def _recover(self):
        for job in list(self.jobs.values()):  # an ended job may be trimmed out of the dict meanwhile
            if job["state"] == "running":
                if abs(job["boot"] - self.boot) > BOOT_SLACK_S:
                    self._end(job, "lost", "the machine rebooted while it ran (boot "
                              f"{time.strftime('%m-%d %H:%M', time.localtime(self.boot))})")
                else:
                    self._watch(job)
            elif job["state"] in ("queued", "waiting") and os.path.exists(f"{job['dir']}/{job_proc.ARGV}"):
                # launched, but the server stopped before its `running` line: the job's own process tells what became
                # of it - never held, or `resume` would run it a second time
                started = os.path.getmtime(f"{job['dir']}/{job_proc.ARGV}")  # written just before the launch
                self._set(job, state="running", wait="", pid=job_proc.read_pid(job["dir"]), t_start=started,
                          boot=self.boot)
                self._watch(job)
            elif job["state"] in ("queued", "waiting"):
                self._set(job, state="held", wait="",
                          reason="was queued when the panel server stopped; resume puts it back in line")

    def _trim(self, always=False):
        # by end time: a long job that ends now is the newest record, whatever its submit time
        ended = sorted((j for j in self.jobs.values() if j["state"] in api.TERMINAL), key=lambda j: j["t_end"])
        drop = ended[:max(0, len(ended) - limits.PANEL_JOBS_KEEP)]
        if not drop and not always:
            return
        for job in drop:
            del self.jobs[job["id"]]
            if os.path.isdir(job["dir"]):
                shutil.rmtree(job["dir"], onerror=lambda fn, p, exc: print(
                    f"[panel] cannot delete {p} of an old job: {exc[1]}", file=sys.stderr, flush=True))
        self.journal.rewrite(self.jobs.values())

    # -- requests
    def submit(self, kind, params, after="", by="cli", agent=""):
        """(Job, None) when queued (it may already run), (Job | None, reason) when refused."""
        params = params or {}
        why = api.validate(kind, params, by, agent)
        with self._lock:
            if not why and after and after not in self.jobs:
                why = f"after: no job {after}"
            if why:
                return None, why
            now = time.time()
            stamp = time.strftime("%y%m%d-%H%M%S", time.localtime(now))
            self._seq += 1
            jid = f"j{stamp}-{self._seq}"
            while jid in self.jobs:
                self._seq += 1
                jid = f"j{stamp}-{self._seq}"
            job = {"id": jid, "kind": kind, "params": dict(params), "cls": api.KINDS[kind]["cls"], "by": by,
                   "agent": agent, "after": after or "", "state": "queued", "wait": "", "reason": "",
                   "t_submit": now, "t_start": 0.0, "t_end": 0.0, "rc": -1, "pid": 0, "boot": 0.0,
                   "dir": f"{self.home}/jobs/{jid}", "run_dir": "", "dialog": ""}
            os.makedirs(job["dir"], exist_ok=True)
            self.jobs[jid] = job
            self.journal.append({"op": "submit", "job": job})
            self._notify(dict(job))
        self.tick()
        job = self.get(jid)
        return job, (job["reason"] if job["state"] == "refused" else None)

    def cancel(self, jid):
        """(Job, None) or (Job | None, reason)."""
        with self._lock:
            job = self.jobs.get(jid)
            if not job:
                return None, f"no job {jid}"
            if job["state"] in api.TERMINAL:
                return dict(job), f"job {jid} already ended {job['state']}"
            if job["state"] == "running" and process_alive(job["pid"], job["t_start"]):
                why = stop_tree(job["pid"])
                if why:
                    return dict(job), f"cannot stop pid {job['pid']}: {why}"
            self._end(job, "cancelled", "cancelled on request")
            return dict(job), None

    def resume(self):
        with self._lock:
            held = [j for j in self.jobs.values() if j["state"] == "held"]
            for job in held:
                self._set(job, state="queued", reason="")
        if held:
            self.tick()
        return [j["id"] for j in held]

    def note_dialog(self, window):
        """A warning window (api.Window, dialog true) appeared: the running GPU job is the one it stalls."""
        with self._lock:
            for job in self.jobs.values():
                if job["state"] == "running" and job["cls"] == "GPU" and job["dialog"] != window["title"]:
                    self._set(job, dialog=window["title"])

    # -- reads
    def get(self, jid):
        with self._lock:
            job = self.jobs.get(jid)
            return dict(job) if job else None

    def listing(self):
        """[Job], newest first."""
        with self._lock:
            return [dict(j) for j in reversed(list(self.jobs.values()))]

    def order(self):
        """Job ids in start order: the queued and waiting jobs in submit order."""
        with self._lock:
            return [j["id"] for j in self.jobs.values() if j["state"] in ("queued", "waiting")]

    # -- the scheduler
    def tick(self):
        """One pass: running jobs checked, every head that may start started. The watcher calls it every
        limits.PANEL_POLL_S; submit and resume call it at once."""
        with self._sched:
            with self._lock:
                for job in [j for j in self.jobs.values() if j["state"] == "running"]:
                    self._watch(job)
            for job in self._due():
                self._start(job)

    def _watch(self, job):
        rc = read_rc(job["dir"])
        if rc is None and not process_alive(job["pid"], job["t_start"]):
            rc = read_rc(job["dir"])  # it may have written rc and exited between the two looks
            if rc is None:
                self._end(job, "lost", f"its process {job['pid']} vanished without an rc file")
                return
        if job["kind"] in ("scenario", "capture") and not job["run_dir"]:
            run_dir = find_run_dir(job)
            if run_dir:
                self._set(job, run_dir=run_dir)
        if rc is not None:
            if rc == 0:
                self._end(job, "done", rc=0)
            else:
                self._end(job, "failed", last_line(f"{job['dir']}/{job_proc.LOG}") or f"rc {rc}", rc=rc)

    def _blocker(self, job, running, facts):
        """None when the job may start now, else the wait reason; ("refuse", reason) when it never will."""
        if job["after"]:
            dep = self.jobs.get(job["after"])
            if dep is None:
                return ("refuse", f"after: job {job['after']} is gone from the journal")
            if dep["state"] in api.TERMINAL and dep["state"] != "done":
                return ("refuse", f"after: job {job['after']} ended {dep['state']}")
            if dep["state"] != "done":
                return f"job {job['after']}"
        if job["cls"] == "CPU":
            return None
        gpu = [j for j in running if j["cls"] == "GPU"]
        if gpu:
            return f"job {gpu[0]['id']}"
        if job["cls"] == "BUILD":
            return None
        build = [j for j in running if j["cls"] == "BUILD"]
        if build:
            return f"job {build[0]['id']}"
        if "holder" not in facts:
            facts["holder"] = api.gpu_holder()
        holder = facts["holder"]
        if holder and holder["lock_pid"]:
            return f"lock pid {holder['lock_pid']}" if holder["lock_pid"] > 0 else "lock being written"
        if holder:
            return f"{', '.join(holder['programs'])} alive"
        if "builds" not in facts:
            facts["builds"] = api.builds_running()
        if facts["builds"]:
            return f"build {facts['builds'][0].get('tree', '?')}"
        return None

    def _due(self):
        """The jobs to start now (marked by nothing yet); the heads that cannot start become `waiting`."""
        with self._lock:
            running = [j for j in self.jobs.values() if j["state"] == "running"]
            pending = [j for j in self.jobs.values() if j["state"] in ("queued", "waiting")]
            facts, heads, due = {}, set(), []
            for job in pending:
                if job["cls"] != "CPU":
                    if job["cls"] in heads:
                        if job["state"] == "waiting":  # an earlier job came back in line ahead of it
                            self._set(job, state="queued", wait="")
                        continue
                    heads.add(job["cls"])
                why = self._blocker(job, running + due, facts)
                if isinstance(why, tuple):
                    self._end(job, "refused", why[1])
                elif why:
                    if job["state"] != "waiting" or job["wait"] != why:
                        self._set(job, state="waiting", wait=why)
                else:
                    due.append(job)
            return due

    def _start(self, job):
        """Hook chain, argv.json, job_proc - or `refused` / `failed` with the reason."""
        try:
            cmd = api.command_of(job["kind"], job["params"], job["dir"])
        except OSError as e:
            with self._lock:
                self._end(job, "refused", f"cannot read the scenario: {e}")
            return
        scn = None
        if cmd["scn_text"]:
            path = f"{job['dir']}/{os.path.basename(api.scenario_path(job['params']))}"
            if path not in cmd["argv"]:
                with self._lock:
                    self._end(job, "refused", f"api.command_of put the derived scenario elsewhere than {path}")
                return
            scn = {"path": path, "text": cmd["scn_text"]}
        reason, lines = hooks.run_chain(cmd["shell"], job["id"], cmd["cwd"])
        with open(f"{job['dir']}/{job_proc.LOG}", "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
        with self._lock:
            if job["state"] not in ("queued", "waiting"):
                return  # cancelled while the hooks judged it
            if reason:
                self._end(job, "refused", reason)
                return
            with open(f"{job['dir']}/{job_proc.ARGV}", "w", encoding="utf-8") as f:
                json.dump({"argv": cmd["argv"], "env": cmd["env"], "cwd": cmd["cwd"], "scn": scn}, f,
                          ensure_ascii=False, indent=1)
            t = time.time()
            try:
                pid = job_proc.launch(job["dir"])
            except OSError as e:
                self._end(job, "failed", f"cannot start job_proc.py: {e}")
                return
            self._set(job, state="running", wait="", reason="", pid=pid, t_start=t, boot=self.boot)
