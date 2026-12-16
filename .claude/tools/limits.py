#!/usr/bin/env python3
"""limits — the ONLY place where the wrapper's numbers and paths live.

Every hook and tool imports this module; every document names a constant (`limits.GPU_LOCK`), never its value.
The values are the lead's (owner 12-01): the lead changes one with the date and the reason in its comment; the owner's
word on a number overrides it.
`python .claude/tools/limits.py` prints the table (the lead's and an agent's way to read a limit).
"""
import os
import tempfile

RUNNING_MAX_AGE_H = 4     # a run with no stop older than this died with its session


TOPIC_TRIES = 3           # owner 12-01 (G2): failed tries on one scenario path (plans and fix briefs together) before the gauntlet or a drop
PASSDIFF_HOT_REL = 0.25    # AUDIT-3: a pixel counts as changed between two frames when |A-B| exceeds this share of |A|
PASSDIFF_FIRST_HOT = 0.05  # AUDIT-3: the first pass whose changed-pixel share exceeds this is where a temporal defect is born
RATCHET_MINUTES = 30      # owner 12-01 (G6): wall time of `studio.py ratchet` above which it reports the suite as too long (never skips)

# ---- build (build_gate.py) ------------------------------------------------------------------------------------------
BUILD_MIN_MERGES = 1      # 12-01 audit: build after the first hand-in; was 2 (owner 11-05): merge commits since the last good build before the next one
BUILD_WHY_PER_DAY = 12    # 12-16 audit: the Oasis queue and the pool are the limit, 3 a day refused real work; was 3. builds a day that may be forced with BUILD_WHY="reason"
BUILD_MAX_PARALLEL = 2    # owner 11-28: two builds may run at once, never more, each in its own tree

# ---- board --------------------------------------------------------------------------------------------------------
BOARD_BATCH = 15          # owner 11-17: card updates go in batches; Stop is refused at this many queued (11-27: 10 -> 15, one board run per batch)
BOARD_MAX_AGE_H = 8       # ... or when the oldest queued update is older than this AND no run is in flight (11-27)


# ---- machine ------------------------------------------------------------------------------------------------------
SCENARIO_START_S = 900       # audit 12-08: an editor that opens no control socket this long after its own start is hung:
                             # play_scenario takes its stacks and a minidump (hang_stacks.py) instead of waiting forever
MIN_FREE_DISK_GB = 15     # free space on the disk of WORKTREE_ROOT below which nothing is launched or planned

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
LAND_TREE = os.environ.get("DESERT_LAND_TREE", REPO).replace("\\", "/")
WORKTREE_ROOT = os.environ.get("DESERT_WORKTREE_ROOT", "S:/wt" if os.name == "nt" else os.path.expanduser("~/wt"))
STUDIO_HOME = os.environ.get("DESERT_STUDIO_HOME", os.path.expanduser("~/.claude/studio")).replace("\\", "/")
BUILD_LEDGER = os.environ.get("BUILD_GATE_LEDGER", "C:/aftmp/build_ledger.jsonl")
# BUILDPOOL-WIN 11-28: the ONE build pool home of the machine (Tools/BuildPool/README.md «The home»): one daemon, one
# memory budget, one ccache for every tree. build_land.sh exports it as BUILDPOOL_HOME; the CMake module and pool.sh
# read only that variable, so no machine path is written anywhere else in the repository.
BUILD_POOL_HOME = os.path.realpath(os.environ.get("BUILDPOOL_HOME", "S:/BuildPool" if os.name == "nt"
                                 else os.path.expanduser("~/BuildPool"))).replace("\\", "/")
SCRATCH = os.environ.get("DESERT_SCRATCH", "S:/DesertEngine-scratch" if os.name == "nt"
                         else os.path.join(os.path.dirname(REPO), "DesertEngine-scratch")).replace("\\", "/")

PIPELINE = STUDIO_HOME + "/pipeline.json"
BOARD_STATE = STUDIO_HOME + "/board.json"
EVENTS = STUDIO_HOME + "/events.csv"
GUARD_LOG = STUDIO_HOME + "/log.jsonl"
AGENT_STATE = STUDIO_HOME + "/agents"


# ---- studio panel (STUDIO-PANEL, GOALS.md section 11; owner 12-15) ----------------------------------------------------
# One local server + page; the lead, the agents and the page act through its API (scripts/Dev/oasis.py). The panel
# reads the files the tools already write and starts the same guarded entry points (studio_panel/api.py KINDS).
PANEL_HOME = STUDIO_HOME + "/panel"   # jobs.jsonl (the journal, fsynced), jobs/<id>/ (argv.json, out.log, rc), cache/, seen.json
PANEL_PORT = 47100                    # bound to 127.0.0.1 only: nothing outside this PC reaches it (GOALS section 11)
PANEL_POLL_S = 0.5                    # the watcher tick (12-15: 315 stats 6.6 ms, pipeline.json 8.5 ms, EnumWindows 1 ms)
PANEL_EVENT_MAX_S = 2                 # owner 12-15: an event (a lead-started run, a frame, a build step) is on the page within this
PANEL_JOBS_KEEP = 500                 # finished jobs kept by the journal fold; an older job's directory is deleted with it
PANEL_START_S = 5                     # scripts/Dev/oasis.py waits this long for a server it started itself before it refuses
GPU_LOCK = os.path.join(tempfile.gettempdir(), "desert-gpu-run.lock").replace("\\", "/")  # play_scenario's machine-wide lock (fba68bc60)
GPU_HOLD_WAIT_S = 3600  # gpu_hold.py: a landing build waits this long for the scenario on the GPU before it refuses
AFTMP = os.environ.get("DESERT_AFTMP", "S:/aftmp" if os.name == "nt" else os.path.expanduser("~/aftmp")).replace("\\", "/")  # logs, captures, designs
MINIDUMP_DIR = "C:/Windows/Minidump"  # one .dmp per bugcheck (12-15: 12:04, 15:37, 18:07); the code is read from System event 1001
# ---- progress records (STUDIO-PANEL-UX, owner 12-16: «не понятно какая щас сборка ее ход») ----------------------------
# Every long wrapper step (build_land.sh, studio.py ratchet, play_scenario.py) writes ONE record of its own (.claude/tools/progress.py); the panel derives
# «Сейчас» from them. Numbers measured 12-16 on this PC:
PROGRESS_DIR = os.environ.get("DESERT_PROGRESS_DIR", STUDIO_HOME + "/progress").replace("\\", "/")  # <id>.json per record
PROGRESS_KEEP_H = 48          # an ended record older than this is deleted by the next record that opens
SLEEP_GAP_S = 30              # wall time minus awake time (QueryUnbiasedInterruptTime) above this = the PC slept


def table():
    rows = []
    for name, value in sorted(globals().items()):
        if name.isupper() and isinstance(value, (int, tuple, str, dict)):
            rows.append(f"{name} = {value!r}")
    return "\n".join(rows)


if __name__ == "__main__":
    print(table())


# The lead /clears (not /compacts) at a batch boundary above this context: the state is on disk (CLAUDE.md, the memory, git).
LEAD_FLOOR = 30_000        # TOKEN-AUDIT2 11-27: the lead context right after /clear (system + tools + CLAUDE.md + MEMORY.md); re-measure after a tool change
CLEAR_AT = LEAD_FLOOR + 150_000  # owner 12-01 audit: the lead clears after a landing, not every ~20 requests; was +25k. TOKEN-AUDIT2: /clear when the history passes 25k above the floor; one /clear (~49k) pays back in ~11 requests

NSIGHT_HOST = "C:/Program Files/NVIDIA Corporation/Nsight Graphics 2026.4.1/host/windows-desktop-nomad-x64"  # ngfx-capture, ngfx-mcp
CAPTURE_COUNTDOWN_MS = 150000  # AUDIT-3 #8: Runtime settles (shaders, streaming, GI history) before `Захват` grabs frames
