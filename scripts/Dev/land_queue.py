#!/usr/bin/env python3
"""land_queue - the contract of the landing queue (STUDIO-QUEUE, GOALS.md section 14). Written in full by the
architect, committed by the lead before any package starts, edited by no package (a needed change is a
CONTRACT-BREAK line in the package's report). Everything the packages must agree on lives here and only here:

  1. the unit (what lands as one piece), its states and who moves it:
       queued     studio.py accept (package D) calls enqueue() when the unit is complete
       train      the lander (package A, scripts/Dev/lander.py) took it into a train
       landed     the lander pushed dev with it, deleted its branches on origin and locally, ran `studio.py landed`
       red        the lander ejected it (a gate it alone broke) and ran `studio.py failed CODE SCN "cause" --run DIR`
       conflict   the lander could not merge it onto the dev tip, or it carries commits of another unlanded unit
       withdrawn  studio.py drop (D) or the author took it back (withdraw())
  2. the train record (one cycle of the lander over the dev tip) and its phases;
  3. the file classes of the file -> scenario map, the map file and the `[ShaderUse]` log line the editor writes
     (package C writes it, package B reads it);
  4. the Map protocol (package B, scripts/Dev/scn_map.py) and the Tests protocol (package C,
     scripts/Dev/queue_tests.py) as module-level functions the lander (A) calls;
  5. the gate scenarios (the same set `studio.py ratchet` plays) and the branch archive rule (archive/<name> tag,
     pushed, then the branch deleted on origin and locally) - one implementation each, called by A and D.

Commands of .claude/tools/studio.py the lander runs (D implements them):
  studio.py landed CODE                              stage queue -> done (the unit's branches are already gone)
  studio.py failed CODE SCN "cause" --run RUN_DIR     stage queue -> code, the topic try, RUN_DIR/debug.md to the author
  studio.py drop CODE "why"                           a feature whose branches the TTL sweep archived
Numbers and paths are limits.py's (QUEUE_*, STALE_BRANCH_H, MAC_CODES, STUDIO_HOME, WORKTREE_ROOT, REPO, TRUNK).
"""
import glob
import json
import os
import re
import subprocess
import sys
import time
from contextlib import contextmanager
from typing import Protocol, TypedDict

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))).replace("\\", "/")
sys.path.insert(0, REPO + "/.claude/tools")
import limits  # noqa: E402
import pipeline  # noqa: E402  has_threshold(): the one reading of a scenario's `Порог` steps

HOME = limits.QUEUE_HOME
UNITS = HOME + "/units.jsonl"      # append-only: every change of a unit is one full Unit line; the last line wins
TRAINS = HOME + "/trains.jsonl"    # append-only: every change of a train is one full Train line; the last line wins
MAP = HOME + "/map.json"           # Map: written by scn_map.record() only
BASELINE = HOME + "/baseline.json"  # {dev sha: {"scenarios": {rel: verdict line}, "tests": {suite: "PASS"|"FAIL"}}}; A only
LOCK = HOME + "/queue.lock"
LOCK_STALE_S = 60  # a journal append takes milliseconds; a lock file this old was left by a killed process

# ---- 1. units -------------------------------------------------------------------------------------------------------
UNIT_STATES = ("queued", "train", "landed", "red", "conflict", "withdrawn")
UNIT_DONE = ("landed", "red", "conflict", "withdrawn")


class Unit(TypedDict):
    id: str           # "CODE" (a whole feature) or "CODE-L" (one package of a feature with a `Настройка:`)
    code: str         # the feature code in pipeline.json
    letters: list     # package letters in the unit
    branches: list    # their branches (task/CODE-L), merged in letter order
    heads: dict       # {branch: sha at enqueue}; a branch that moved after enqueue is re-read by the lander
    dark: str         # the design's `Настройка:` name the unit lands behind (default off), "" for a whole feature
    scenarios: list   # the design's own acceptance scenarios (repo-relative): always played for this unit
    state: str        # UNIT_STATES
    t_ready: float    # «код готов»: the last package hand-in of the unit
    t_queued: float
    t_end: float      # 0 until UNIT_DONE
    train: str        # the train that holds or held it, "" while queued
    run: str          # red: the run folder of the failed step; conflict: ""
    reason: str       # red / conflict / withdrawn: one line


# ---- 2. trains ------------------------------------------------------------------------------------------------------
PHASES = ("merge", "checks", "build", "tests", "scenarios", "bisect", "land", "done")


class Train(TypedDict):
    id: str           # "t<yymmdd>-<HHMMSS>"
    base: str         # the dev sha the train started from
    units: list       # unit ids in merge order
    head: str         # the merged sha that was built and played
    phase: str        # PHASES
    build_log: str
    tests: dict       # TestsResult
    selected: list    # scenarios chosen by the map (repo-relative), in play order
    results: dict     # {scenario: {"verdict": first line of result.txt, "run": run dir}}
    ejected: list     # unit ids ejected by this train
    landed: list      # unit ids landed by this train
    t_start: float
    t_end: float      # 0 while running
    verdict: str      # "" while running, then "PASS", "FAIL <one line>"


# ---- 3. the map: file classes, map file, the editor's log line --------------------------------------------------------
# A changed file falls into the FIRST class whose pattern matches its repo-relative path. What each class selects:
#   scenario  the scenario itself
#   shader    the scenarios whose last recorded run used a program whose include closure contains the file
#   project   the scenarios whose `Проект` line names that project folder
#   tooling   no scenario (the tests still run)
#   code      every gate scenario: C++ coverage per translation unit is not recorded by any run
FILE_CLASSES = (
    ("scenario", re.compile(r"^Scenarios/.+\.scn$")),
    ("shader", re.compile(r"^Editor/Resources/Shaders/.+\.(?:shader|glslh)$")),
    ("project", re.compile(r"^(Projects/[^/]+)/")),
    ("tooling", re.compile(r"^(?:\.claude/|scripts/|Docs/|CLAUDE\.md$)|\.md$")),
    ("code", re.compile(r".")),
)

# The editor writes one line per VulkanShader it creates (graphics, compute, ray tracing, materials):
#   [ShaderUse] <the shader asset's file path, forward slashes>
SHADER_USE = re.compile(r"\[ShaderUse\] (\S[^\r\n]*?)\s*$")


class MapRecord(TypedDict):
    head: str         # the commit of the build the run was played on (run_dir/tree.txt)
    run: str          # the run folder the record was read from
    project: str      # "Projects/<P>" from the scenario's `Проект` line, "" without one
    programs: list    # repo-relative shader paths of its [ShaderUse] lines, sorted, unique
    t: float


class Selection(TypedDict):
    scenarios: list   # repo-relative, the unit's own scenarios first
    why: dict         # {scenario: [changed files that selected it]}
    everything: bool  # a `code` file (or a scenario without a record) selected every gate scenario
    reason: str       # one line: "12 files: 3 shader, 9 code -> all 14" or "2 shader -> 7 of 14"


def file_class(rel):
    """(class, key) of a repo-relative path; key is the project folder for `project`, else the path."""
    rel = rel.replace("\\", "/")
    for name, rx in FILE_CLASSES:
        m = rx.search(rel)
        if m:
            return name, (m.group(1) if name == "project" else rel)
    return "code", rel  # unreachable: the last class matches every non-empty path


class Map(Protocol):
    """scripts/Dev/scn_map.py (package B) as module-level functions; the lander (A) calls only these."""

    def select(self, tree: str, base: str, head: str, own: list, gates: list) -> Selection:
        """The scenarios a change base..head of TREE must play: own (the unit's design scenarios) + the gates the
        changed files reach by FILE_CLASSES. A gate scenario with no MapRecord is selected by any non-tooling file."""

    def record(self, tree: str, scn: str, run_dir: str) -> int:
        """Replace the MapRecord of scn from run_dir/editor.log; returns the number of programs. Called after EVERY
        run the lander plays, so a record is never older than the scenario's last queue run."""

    def explain(self, tree: str, rel: str) -> list:
        """The scenarios one file selects today (the lead's question «what does this file touch»)."""


# ---- 4. tests -------------------------------------------------------------------------------------------------------
class TestsResult(TypedDict):
    rc: int           # 0 every suite passed, 1 a suite failed, 2 the runners could not be read or started
    suites: int
    failed: dict      # {suite: [up to 5 failed test names]}
    seconds: float
    log: str          # the folder of the runners' outputs


class Tests(Protocol):
    """scripts/Dev/queue_tests.py (package C) as a module-level function."""

    def run(self, tree: str) -> TestsResult:
        """Every suite of TREE/build/TestManifest.txt not in TestNeedsVulkanDevice.txt, by its runner, the runners in
        parallel, each capped at limits.QUEUE_TESTS_S; on the CPU, never under the GPU lock."""


# ---- the journal ----------------------------------------------------------------------------------------------------
@contextmanager
def locked():
    os.makedirs(HOME, exist_ok=True)
    t0 = time.time()
    while True:
        try:
            fd = os.open(LOCK, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            os.write(fd, str(os.getpid()).encode())
            os.close(fd)
            break
        except FileExistsError:
            try:
                if time.time() - os.path.getmtime(LOCK) > LOCK_STALE_S:
                    os.remove(LOCK)
                    continue
            except OSError:
                continue
            if time.time() - t0 > LOCK_STALE_S:
                raise TimeoutError(f"{LOCK} held longer than {LOCK_STALE_S} s")
            time.sleep(0.05)
    try:
        yield
    finally:
        try:
            os.remove(LOCK)
        except OSError:
            pass


def _append(path, record):
    with locked():
        with open(path, "a", encoding="utf-8") as f:
            f.write(json.dumps(record, ensure_ascii=False) + "\n")
            f.flush()
            os.fsync(f.fileno())


def _fold(path):
    out = {}
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    rec = json.loads(line)
                except ValueError:
                    continue  # a line torn by a crash mid-write; the next full line of that id wins
                out[rec["id"]] = rec
    except OSError:
        pass
    return out


def put_unit(unit: Unit):
    _append(UNITS, unit)


def put_train(train: Train):
    _append(TRAINS, train)


def units():
    """{id: Unit}, the latest line of each."""
    return _fold(UNITS)


def trains():
    """[Train] in start order, the latest line of each."""
    return sorted(_fold(TRAINS).values(), key=lambda t: t["t_start"])


def git(tree, *args):
    r = subprocess.run(["git", "-C", tree, *args], capture_output=True, text=True, encoding="utf-8", errors="replace")
    return r.returncode, (r.stdout + r.stderr).strip()


def enqueue(code, letters, branches, dark, scenarios, t_ready):
    """Queue a unit; returns None, or the refusal (the unit is already live, a branch is missing on origin)."""
    uid = code if not dark else f"{code}-{''.join(letters)}"
    live = units().get(uid)
    if live and live["state"] in ("queued", "train"):
        return f"{uid} уже {live['state']}"
    heads = {}
    git(limits.REPO, "fetch", "origin", "--quiet")
    for br in branches:
        rc, sha = git(limits.REPO, "rev-parse", "--verify", "--quiet", f"origin/{br}^{{commit}}")
        if rc:
            return f"{br} нет на origin: пакет не запушен"
        heads[br] = sha
    put_unit({"id": uid, "code": code, "letters": list(letters), "branches": list(branches), "heads": heads,
              "dark": dark, "scenarios": list(scenarios), "state": "queued", "t_ready": t_ready,
              "t_queued": time.time(), "t_end": 0.0, "train": "", "run": "", "reason": ""})
    return None


def withdraw(uid, why):
    u = units().get(uid)
    if not u or u["state"] in UNIT_DONE:
        return f"{uid}: нет живой единицы очереди"
    u.update(state="withdrawn", reason=why[:200], t_end=time.time())
    put_unit(u)
    return None


# ---- 5. gates and branches ------------------------------------------------------------------------------------------
def gate_scenarios(tree):
    """Repo-relative scenarios that guard what was green: tracked, with a `Порог` step, PASS in an earlier ratchet
    file (limits.STUDIO_HOME/ratchet-*.txt) or train, never a knock-out (-KO, -KO2 ...). Sorted."""
    tree = tree.replace("\\", "/")
    _, tracked = git(tree, "ls-files", "--", "Scenarios")
    green = set()
    for past in glob.glob(f"{limits.STUDIO_HOME}/ratchet-*.txt"):
        with open(past, encoding="utf-8", errors="replace") as f:
            green |= {line.split("\t")[0] for line in f if "\tPASS" in line}
    for t in trains():
        green |= {scn for scn, r in t["results"].items() if r["verdict"].startswith("PASS")}
    out = []
    for rel in tracked.splitlines():
        rel = rel.strip()
        if not rel.endswith(".scn") or rel not in green:
            continue
        if re.search(r"-KO\d*$", os.path.splitext(os.path.basename(rel))[0]):
            continue
        if pipeline.has_threshold(os.path.join(tree, rel)):
            out.append(rel)
    return sorted(out)


def mac_branch(name):
    """A branch of the Mac's queue (owner: never touched on Windows)."""
    return any(code in name for code in limits.MAC_CODES)


def archive_branch(repo, branch):
    """Tag archive/<name> at the branch (pushed), then delete it on origin and locally. Returns (tag, problems);
    a branch already in limits.TRUNK is only deleted (no tag). Never a Mac branch."""
    if mac_branch(branch):
        return "", [f"{branch}: ветка Mac — не трогается"]
    problems = []
    ref = next((r for r in (branch, "origin/" + branch)
                if git(repo, "rev-parse", "--verify", "--quiet", r + "^{commit}")[0] == 0), "")
    if not ref:
        return "", []
    tag = ""
    if git(repo, "merge-base", "--is-ancestor", ref, limits.TRUNK)[0] != 0:
        _, sha = git(repo, "rev-parse", "--short=9", ref)
        tag = "archive/" + branch.split("/", 1)[-1]
        rc, at = git(repo, "rev-parse", "--short=9", "--verify", "--quiet", f"refs/tags/{tag}^{{commit}}")
        if rc == 0 and at != sha:
            tag += "-" + sha
        if (rc != 0 or at != sha) and git(repo, "tag", tag, ref)[0] != 0:
            return "", [f"{branch}: тег {tag} не создан — ветка оставлена"]
        rc, out = git(repo, "push", "origin", f"refs/tags/{tag}")
        if rc:
            return "", [f"{branch}: тег {tag} не отправлен ({out[-120:]}) — ветка оставлена"]
    if git(repo, "rev-parse", "--verify", "--quiet", f"refs/remotes/origin/{branch}")[0] == 0:
        rc, out = git(repo, "push", "origin", "--delete", branch)
        if rc:
            problems.append(f"{branch}: на origin не удалена ({out[-120:]})")
    if git(repo, "rev-parse", "--verify", "--quiet", f"refs/heads/{branch}")[0] == 0:
        rc, out = git(repo, "branch", "-D", branch)
        if rc:
            problems.append(f"{branch}: локально не удалена ({out[-120:]})")
    return tag, problems
