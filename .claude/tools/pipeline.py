#!/usr/bin/env python3
"""pipeline - what is left of the retired feature pipeline: readers of its state file and two helpers.

State: limits.PIPELINE (JSON: features with their stage, the run registry, topics, the board queue). Nothing writes
it since the 12-16 audit; load() reads it for the Oasis panel (scripts/Dev/studio_panel/readers.py), build_gate.py and
auto_compact.py (live_runs / unaccepted: is an agent of the old registry still running or not accepted).
has_threshold: a scenario with a `Порог` step (studio.py ratchet). git: one git call with a time cap.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import time

import limits

STAGES = ("design", "code", "review", "build", "accept", "land", "done", "dropped")
NOT_COUNTED = ("explore", "board", "observer")  # observer: owner 12-01, one process watcher beside the slots
WRITERS = ("engineer", "fixer", "general-purpose")

TOPIC_OUTCOMES = ("open", "failed", "dropped", "landed")
_SCN_THRESHOLD = re.compile(r"^[ \t]*Порог[ \t]+\S+[ \t]+\S+[ \t]+\S+[ \t]+\S+", re.M)       # scenario step


def has_threshold(scn_path):
    """The scenario file carries a `Порог <frame> <metric> <op> <number>` step: it can go red on its own."""
    try:
        with open(scn_path, encoding="utf-8", errors="replace") as f:
            return bool(_SCN_THRESHOLD.search(f.read()))
    except OSError:
        return False


# ---- state ----------------------------------------------------------------------------------------------------------
def _read_state(path):
    try:
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def load():
    """The state; a torn file (12-15: a BSOD left pipeline.json as zeros) falls back to the last good copy, and the
    torn bytes are kept aside so the next save never silently replaces the only evidence with an empty state."""
    s = _read_state(limits.PIPELINE)
    if s is None and os.path.exists(limits.PIPELINE):
        torn = "%s.torn-%d" % (limits.PIPELINE, int(time.time()))
        if not any(n.startswith(os.path.basename(limits.PIPELINE) + ".torn-") for n in os.listdir(limits.STUDIO_HOME)):
            shutil.copyfile(limits.PIPELINE, torn)
        s = _read_state(limits.PIPELINE + ".bak")
        print("[pipeline] %s is unreadable; state taken from %s.bak (%s)" % (
            limits.PIPELINE, limits.PIPELINE, "found" if s is not None else "missing too - empty state"), file=sys.stderr)
    if s is None:
        s = {}
    s.setdefault("v", 1)
    for k in ("features", "runs", "stalls", "topics"):
        s.setdefault(k, {})
    s.setdefault("board_queue", [])
    s.setdefault("night_until", 0)
    return s


def boot_time():
    """Epoch seconds of the machine's last boot (0 when unknown): an agent launched before it died with the machine."""
    try:
        import ctypes
        ctypes.windll.kernel32.GetTickCount64.restype = ctypes.c_uint64
        return time.time() - ctypes.windll.kernel32.GetTickCount64() / 1000.0
    except (AttributeError, OSError):
        return 0.0


def is_live(run):
    # 12-16: a BSOD at 20:36 left AA-ONE "live" and refused its relaunch - a run older than the boot is dead.
    t0 = run.get("t0", 0)
    return not run.get("t1") and t0 > boot_time() and time.time() - t0 < limits.RUNNING_MAX_AGE_H * 3600


def live_runs(s):
    return {a: r for a, r in s["runs"].items() if is_live(r) and r.get("type") not in NOT_COUNTED}


def unaccepted(s):
    """Codes of writer runs that stopped and were never accepted (the retired `studio.py accept`)."""
    return sorted({r["code"] for r in s["runs"].values()
                   if r.get("t1") and not r.get("accepted") and r.get("type") in WRITERS})


# worktree/merge/checkout touch the whole tree: 60 s timed out on the Windows HDD
SLOW_GIT = {"worktree", "merge", "checkout"}


def git(tree, *args):
    try:
        r = subprocess.run(["git", "-C", tree] + list(args), capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=600 if args and args[0] in SLOW_GIT else 60)
        return r.returncode, r.stdout.strip()
    except (OSError, subprocess.SubprocessError) as e:
        return 1, str(e)

