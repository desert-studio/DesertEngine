#!/usr/bin/env python3
"""limits — the ONLY place where the wrapper's numbers and paths live.

Every hook and tool imports this module; every document names a constant (`limits.MAX_AGENTS`), never its value.
The values are the lead's (owner 12-01): the lead changes one with the date and the reason in its comment; the owner's
word on a number overrides it.
`python .claude/tools/limits.py` prints the table (the lead's and an agent's way to read a limit).
"""
import os
import tempfile

# ---- people -------------------------------------------------------------------------------------------------------
MAX_AGENTS = 7            # lead 12-04 (flicker root, two audits, a 4-package memory batch and a look defect at once); lead 12-01 (owner: lines run as parallel agents); was 4, owner 10-30: live agents at once (Explore and board are not counted)
NIGHT_MAX_AGENTS = 3      # owner 10-22: the ceiling while night mode is on
NIGHT_MIN_AGENTS = 3      # owner 10-22: the floor while night mode is on
DEFAULT_MIN_AGENTS = 0    # owner 12-01 audit: no busy floor; was 1 (11-24): the floor when FLOOR_FILE is absent; the owner's pause writes 0 into it
RUNNING_MAX_AGE_H = 4     # a run with no stop older than this died with its session

# ---- one run ------------------------------------------------------------------------------------------------------
FIX_CALLS = (72, 80, 100)        # warn, soft limit, hard cap of a one-defect fix (owner 10-22, 10-23)
FEATURE_CALLS = (100, 120, 140)  # the same for engineer / architect / reviewer (owner 11-27; was 270/300/320)
CONTEXT_MAX = (170_000, 190_000)  # owner 12-01 audit: one agent finishes its package; was 85k/100k (11-27): a worker's context (tokens) - warn, then the finishing window opens
CONTEXT_FINISH_CALLS = 8        # owner 11-27: calls left after CONTEXT_MAX - commit, push, REMAINDER; the rest goes to a fresh agent
CONTEXT_TAIL_BYTES = 262_144    # how much of a worker's transcript tail is read to find its last context size
FIX_READ_LINES = 150             # code is read by ranges of at most this many lines
FEATURE_READ_LINES = 400
FIX_BRIEF = (2, 900)             # «## Сделать»: numbered items, characters (owner 10-05)
FEATURE_BRIEF = (10, 5000)
REPORT_MAX_LINES = 20            # non-empty lines of an agent's final message (owner 09-24)
MAX_SLEEP = 270                  # seconds; the prompt cache lives 5 minutes
WAIT_SLICE = 240                 # seconds one `studio.py wait` call blocks
CONTINUE_MAX = 50                # owner 11-23: SendMessage to an agent past this many calls is refused
LEAD_OUTPUT_CAP = 6000           # characters one lead command may print (owner 11-25)

# ---- one feature --------------------------------------------------------------------------------------------------
PACKAGE_READ_CHARS = 120_000  # owner 12-01 (PROCESS-GATES G3; was 250k, SUPREME A hit the context cap twice): a package's owned files, read volume checked at design hand-in
PACKAGE_STEPS = 8         # owner 12-01 (G3): numbered items of one «### Пакет» of a design
MAX_PACKAGES = 4          # owner 11-26: a design is 1..4 PARALLEL engineer runs over disjoint files
FEATURE_MAX_AGE_H = 24    # owner 11-26: nothing is stretched over days; an older unlanded feature stops new plans
STALL_PASSES = 2          # owner 10-22: hand-ins without a new commit before «## Пересмотр» is demanded
ROOT_AFTER_LANDINGS = 2   # lead 12-04 (owner: "stop fixing consequences"): landings on one subject family within ROOT_WINDOW_DAYS before the next architect or fix must hunt the root (Fable, effort xhigh, «Корень:»)
ROOT_WINDOW_DAYS = 7
TOPIC_TRIES = 3           # owner 12-01 (G2): failed tries on one scenario path (plans and fix briefs together) before the gauntlet or a drop
PASSDIFF_HOT_REL = 0.25    # AUDIT-3: a pixel counts as changed between two frames when |A-B| exceeds this share of |A|
PASSDIFF_FIRST_HOT = 0.05  # AUDIT-3: the first pass whose changed-pixel share exceeds this is where a temporal defect is born
# AUDIT-3 (owner 12-09 "everything used, and used when it is the right one"): a defect brief names its kind
# (`Дефект: <kind>`) and its `Прибор:` must be an artifact of that kind. Kind -> regex on the artifact path.
DEFECT_KINDS = {
    "отказ": r"\.(log|txt)$",                       # a deterministic refusal line in a log is enough
    "логика": r"\.(log|txt)$",                      # gameplay/camera logic: probe lines ([PawnProbe] ...) in editor.log
    "валидация": r"\.(log|txt)$",                   # Vulkan validation log
    "сборка": r"\.(log|txt)$",                      # build log
    "пиксель": r"\.(ngfx-capture|rdc)$|passdiff[\w.-]*\.txt$",  # wrong pixels in one frame: capture, pixel history
    "время": r"passdiff[\w.-]*\.txt$",             # flicker/sparkle/ghosting/popping: passdiff of consecutive frames
    "размытие": r"result\.txt$|\.pfm$",            # smear in motion vs the converged truth at the same pose (12-15): passdiff of a still capture cannot show it
    "цена": r"\.ngfx-gputrace$|result\.txt$|profile[\w.-]*\.(txt|json|csv)$|presentmon[\w.-]*\.csv$",
    "зависание": r"hang-stacks[\w.-]*\.txt$",
    "падение": r"crash[\w.-]*\.txt$|\.dmp$|\.nv-gpudmp$",
}
RUNS_BEFORE_BUILD = 1     # 12-01 audit: build after the first hand-in; was 2 (owner 11-25): hand-ins of one code before a build must have seen it
STALE_BRANCH_H = 24       # owner 10-29: no new step on a branch whose oldest commit not in dev is older
OBSERVE_EVERY_H = 1       # owner 12-01: hours between two runs of the process observer (a fable agent) while the pipeline moved; 3 -> 1 owner 12-01 evening
RATCHET_MINUTES = 30      # owner 12-01 (G6): wall time of `studio.py ratchet` above which it reports the suite as too long (never skips)
GATES_SINCE = "2026-12-01"  # PROCESS-GATES landing day: a feature planned on or before it keeps its design without «Порог»/«Красный:»
MAX_BEHIND = 40           # commits behind dev at which a day-old task branch may not be pushed

# ---- build (build_gate.py) ------------------------------------------------------------------------------------------
BUILD_MIN_MERGES = 1      # 12-01 audit: build after the first hand-in; was 2 (owner 11-05): merge commits since the last good build before the next one
BUILD_WHY_PER_DAY = 3     # builds a day that may be forced with BUILD_WHY="reason"
BUILD_MAX_PARALLEL = 2    # owner 11-28: two builds may run at once, never more, each in its own tree

# ---- board --------------------------------------------------------------------------------------------------------
BOARD_BATCH = 15          # owner 11-17: card updates go in batches; Stop is refused at this many queued (11-27: 10 -> 15, one board run per batch)
BOARD_MAX_AGE_H = 8       # ... or when the oldest queued update is older than this AND no run is in flight (11-27)
RUNS_KEEP = 200           # finished runs kept in pipeline.json

# ---- documents (wrapper_lint.py) ------------------------------------------------------------------------------------
# A skill listed in an agent's `skills:` is loaded whole into every run of that agent, so its length is paid
# on every call of every run; a document that has no budget only grows (run 2 of the wrapper audit, 11-26).
DOC_BUDGET = {            # path: (lines, characters)
    "CLAUDE.md": (30, 3100),
    ".claude/LEAD_PROTOCOL.md": (144, 12700),
    ".claude/LESSONS.md": (120, 16000),
    ".claude/PAINS.md": (40, 9000),       # owner 12-16: the lead's pain list; done items leave for git history
    ".claude/skills/desert-engine-architecture/SKILL.md": (40, 4000),
    ".claude/skills/desert-engine-look/SKILL.md": (30, 2500),
    ".claude/GOALS.md": (90, 16000),
    ".claude/skills/desert-engine-lead/SKILL.md": (95, 11000),  # audit 12-08: feature + spec + gauntlet, loaded by the lead only
    ".claude/skills/desert-engine-dev/SKILL.md": (72, 8700),
    ".claude/skills/desert-engine-verify/SKILL.md": (70, 7800),
    ".claude/skills/desert-engine-debuggers/SKILL.md": (45, 4800),
    "agent": (40, 4000),      # every .claude/agents/*.md
}
DUP_LINE_CHARS = 60       # a normalised line this long may appear in ONE document only
NOT_IN_DEV_LINES = 5      # branches not_in_dev prints at session start (the rest: --all)

# ---- machine ------------------------------------------------------------------------------------------------------
SCENARIO_START_S = 900       # audit 12-08: an editor that opens no control socket this long after its own start is hung:
                             # play_scenario takes its stacks and a minidump (hang_stacks.py) instead of waiting forever
MIN_FREE_DISK_GB = 15     # free space on the disk of WORKTREE_ROOT below which nothing is launched or planned
BLANK_FRAME_BYTES = 30000

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
# Claude Code's auto-memory index of this repository: owner preferences only (audit 12-08), wrapper_lint checks it
MEMORY_INDEX = os.environ.get("DESERT_MEMORY_INDEX", os.path.expanduser(
    "~/.claude/projects/" + __import__("re").sub(r"[^A-Za-z0-9]", "-", REPO.replace("\\", "/")) + "/memory/MEMORY.md")).replace("\\", "/")
LAND_TREE = os.environ.get("DESERT_LAND_TREE", REPO).replace("\\", "/")
WORKTREE_ROOT = os.environ.get("DESERT_WORKTREE_ROOT", "S:/wt" if os.name == "nt" else os.path.expanduser("~/wt"))
STUDIO_HOME = os.environ.get("DESERT_STUDIO_HOME", os.path.expanduser("~/.claude/studio")).replace("\\", "/")
FLOOR_FILE = os.path.expanduser("~/.claude/min_agents")
BUILD_LEDGER = os.environ.get("BUILD_GATE_LEDGER", "C:/aftmp/build_ledger.jsonl")
# BUILDPOOL-WIN 11-28: the ONE build pool home of the machine (Tools/BuildPool/README.md «The home»): one daemon, one
# memory budget, one ccache for every tree. build_land.sh exports it as BUILDPOOL_HOME; the CMake module and pool.sh
# read only that variable, so no machine path is written anywhere else in the repository.
BUILD_POOL_HOME = os.path.realpath(os.environ.get("BUILDPOOL_HOME", "S:/BuildPool" if os.name == "nt"
                                 else os.path.expanduser("~/BuildPool"))).replace("\\", "/")
SCRATCH = os.environ.get("DESERT_SCRATCH", "S:/DesertEngine-scratch")
TRUNK = "origin/dev"

PIPELINE = STUDIO_HOME + "/pipeline.json"
BOARD_STATE = STUDIO_HOME + "/board.json"
EVENTS = STUDIO_HOME + "/events.csv"
LEDGER = STUDIO_HOME + "/ledger.csv"
GUARD_LOG = STUDIO_HOME + "/log.jsonl"
OBSERVER_LOG = STUDIO_HOME + "/observer.jsonl"  # one line per observer run: time and its course corrections
AGENT_STATE = STUDIO_HOME + "/agents"
BRIEFS = STUDIO_HOME + "/briefs"
ARCHIVE = STUDIO_HOME + "/archive"   # <date>-<CODE>/design.md + contract/: a landed feature's design, kept for the Wiki

# ---- landing queue (STUDIO-QUEUE, GOALS.md section 14; owner 12-16) ---------------------------------------------------
# scripts/Dev/lander.py moves every queued unit to dev by itself: trains over the dev tip in QUEUE_TREE, a red unit is
# ejected and the rest go on. Replaces FEATURES_IN_FLIGHT (lead 12-01, 6): the queue's own wait is the WIP limit.
QUEUE_TREE = WORKTREE_ROOT.replace("\\", "/").rstrip("/") + "/LAND-QUEUE"  # the one persistent landing tree; build_gate's LAND- prefix
QUEUE_HOME = STUDIO_HOME + "/queue"   # units.jsonl, trains.jsonl, map.json, baseline.json (scripts/Dev/land_queue.py)
QUEUE_WAIT_H = 2          # owner 12-16 (GOALS 14): «код готов» -> dev; a queued unit older than this stops new plans
QUEUE_TESTS_S = 300       # one test runner's cap in a train (scripts/Dev/suite.sh's own 300 s)
QUEUE_POLL_S = 30         # the lander looks for queued units and a moved dev this often
QUEUE_EXTRA_PROJECTS = ("SceneMigrator", "DesertServer", "DesertNetProbe")  # built in every train beside Editor and DesertCtl (was land_dev.sh)
MAC_CODES = ("NET-", "WP-", "CG-", "CITY-DOWNTOWN")  # owner 11-23..11-28: the Mac's tasks; no Windows tool touches their branches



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
AFTMP = os.environ.get("DESERT_AFTMP", "S:/aftmp" if os.name == "nt" else os.path.expanduser("~/aftmp")).replace("\\", "/")  # logs, captures, designs
MINIDUMP_DIR = "C:/Windows/Minidump"  # one .dmp per bugcheck (12-15: 12:04, 15:37, 18:07); the code is read from System event 1001
# ---- progress records (STUDIO-PANEL-UX, owner 12-16: «не понятно какая щас сборка ее ход») ----------------------------
# Inserted in .claude/tools/limits.py right after MINIDUMP_DIR. Every long wrapper step (land_batch.py, build_land.sh,
# studio.py ratchet, play_scenario.py) writes ONE record of its own (.claude/tools/progress.py); the panel derives
# «Сейчас» from them. Numbers measured 12-16 on this PC:
PROGRESS_DIR = os.environ.get("DESERT_PROGRESS_DIR", STUDIO_HOME + "/progress").replace("\\", "/")  # <id>.json per record
PROGRESS_KEEP_H = 48          # an ended record older than this is deleted by the next record that opens
STALL_MINUTES = {             # no sign of life (beat, log write, a new run file) for longer = «нет хода» on the page
    "scenario": 5,            # longest legit silence of 80 editor.logs 95 s (a shader compile), median 5 s
    "build": 12,              # longest gap between ninja edge ends 510 s (.ninja_log, unity TUs)
    "chain": 5,               # land/ratchet between children: a merge, a census, a ratchet row write
}
SLEEP_GAP_S = 30              # wall time minus awake time (QueryUnbiasedInterruptTime) above this = the PC slept
PANEL_RECENT_H = 24           # «Недавно» on the page: roots ended within this; older ones only in the history views


def table():
    rows = []
    for name, value in sorted(globals().items()):
        if name.isupper() and isinstance(value, (int, tuple, str, dict)):
            rows.append(f"{name} = {value!r}")
    return "\n".join(rows)


if __name__ == "__main__":
    print(table())

# Owner 11-27 (a night = 6 % of the weekly limit; measured 11-27: the lead 22.5 %, workers 77.5 %): the lead writes nothing until the owner asks
# for news; a turn the owner did not start ends without text (silence_guard.py). One line for a decision only the
# owner can make fits under this cap.
SILENT_TEXT_MAX = 20

# Owner 11-27 «сократить в 5 раз» (LEAD-SPEND-5X PLAN.md): the worker owns its chain - code, its own reviewer in the
# foreground, fixes in its warm context, `studio.py accept` - so the lead wakes once per task, not ~10 times.
CHAIN_REVIEWS = 1         # reviewer runs one worker may launch (owner 11-27: one review, never a second)
# The lead /clears (not /compacts) at a batch boundary above this context: the state is on disk (studio.py digest).
LEAD_FLOOR = 30_000        # TOKEN-AUDIT2 11-27: the lead context right after /clear (system + tools + CLAUDE.md + MEMORY.md); re-measure after a tool change
CLEAR_AT = LEAD_FLOOR + 150_000  # owner 12-01 audit: the lead clears after a landing, not every ~20 requests; was +25k. TOKEN-AUDIT2: /clear when the history passes 25k above the floor; one /clear (~49k) pays back in ~11 requests

# SPEND 11-27: one acceptance agent plays one scenario run; a repeat or a second scenario is a fresh agent.
ACCEPTANCE_RUNS = 2  # 12-01 audit: two unchanged runs measure the noise; was 1
NSIGHT_HOST = "C:/Program Files/NVIDIA Corporation/Nsight Graphics 2026.4.1/host/windows-desktop-nomad-x64"  # ngfx-capture, ngfx-mcp
CAPTURE_COUNTDOWN_MS = 150000  # AUDIT-3 #8: Runtime settles (shaders, streaming, GI history) before `Захват` grabs frames
