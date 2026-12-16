#!/usr/bin/env python3
"""lander - the landing queue's one process: the only writer of units and trains (scripts/Dev/land_queue.py) and of dev.

  python scripts/Dev/lander.py serve              the loop, every limits.QUEUE_POLL_S: sweep stale branches; while units
                                                  are queued, run a train over the dev tip. One process (lander.pid)
  python scripts/Dev/lander.py status             units, the train and its phase, how long the oldest unit waits
  python scripts/Dev/lander.py eject UNIT "why"   the lead takes a unit out: red, back to its author

A train (design STUDIO-QUEUE «Архитектура»; Zuul's dependent pipeline over bors' adaptive batch, «Not Rocket Science»):
every queued unit merged in t_ready order over origin/dev in limits.QUEUE_TREE -> the checks the old land_dev.sh made ->
one build (a panel job) -> the CPU tests -> the scenarios scn_map selects -> dev pushed as a fast-forward of what was
built. A red step ejects only the units that broke it: the files of the error lines, the map, or halves built over the
same base; the others are the next train at once. A red whose base verdict nobody measured is measured on a base build
before it counts as a regression (baseline.json). The journal and limits.QUEUE_HOME/lander.log are what the lead reads.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import time
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import land_queue as Q  # noqa: E402  (puts .claude/tools on sys.path)
import limits  # noqa: E402
import pipeline as P  # noqa: E402
import oasis  # noqa: E402  the studio panel's one client: build and scenario jobs, GPU and build slots are its own
import queue_tests  # noqa: E402  land_queue.Tests (package C)
import scn_map  # noqa: E402  land_queue.Map (package B)

REPO = Q.REPO
TREE = limits.QUEUE_TREE
STUDIO = REPO + "/.claude/tools/studio.py"
PID = Q.HOME + "/lander.pid"
LOG = Q.HOME + "/lander.log"
BUILDS = Q.HOME + "/builds"
SWEPT = ("task/", "int/", "land/", "studio-base/", "bisect/")
LIVE = ("queued", "train")
LEGACY = re.compile(r"^\+.*\b(?:Legacy|Compat)[A-Za-z_]*\b")
ERROR_FILE = re.compile(r"(?:[A-Za-z]:)?[\w.\\/-]+\.(?:cpp|hpp|h|inl|mm|c|cmake|shader|glslh|txt)\b")
OBJECT_DIR = re.compile(r"(?:^|/)CMakeFiles/[^/]+\.dir/")


class Infra(Exception):
    """The machine, not a unit, stopped the train (the panel refused, the tree is dirty, the base does not build): the
    train ends without ejecting anybody and is not repeated until dev or a queued branch moves."""


class Eject(Exception):
    """A train step ejected units (already settled red): the rest are the next train."""


# ---- small things ---------------------------------------------------------------------------------------------------
def say(msg):
    line = f"{time.strftime('%m-%d %H:%M:%S')} {msg}"
    print(line, flush=True)
    os.makedirs(Q.HOME, exist_ok=True)
    with open(LOG, "a", encoding="utf-8") as f:
        f.write(line + "\n")


def out(tree, *args):
    """stdout lines of a git command, None when it failed (stderr is never parsed as data)."""
    r = subprocess.run(["git", "-C", tree, *args], capture_output=True, text=True, encoding="utf-8", errors="replace")
    return None if r.returncode else [x for x in r.stdout.splitlines() if x.strip()]


def must(tree, *args):
    rc, text = Q.git(tree, *args)
    if rc:
        raise Infra(f"git {' '.join(args[:3])}: {text[-200:]}")
    return text


def sha(tree, ref):
    rc, text = Q.git(tree, "rev-parse", "--verify", "--quiet", ref + "^{commit}")
    return "" if rc else text


def ancestor(tree, a, b):
    return Q.git(tree, "merge-base", "--is-ancestor", a, b)[0] == 0


def tooling_only(tree, a, b):
    files = out(tree, "diff", "--name-only", a, b)
    return files is not None and all(Q.file_class(f)[0] == "tooling" for f in files)


def run_py(argv, cwd):
    r = subprocess.run([sys.executable, *argv], cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    return r.returncode, (r.stdout + r.stderr).strip()


def studio(*args):
    rc, text = run_py([STUDIO, *args], REPO)
    say(f"studio.py {' '.join(args[:2])}: rc {rc} {text[-300:]}")
    return rc


def alive(pid):
    if os.name == "nt":
        from guard_shell import process_names
        return pid in process_names()
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def first_line(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.readline().strip()
    except OSError:
        return ""


def features():
    return P.load()["features"]


# ---- the panel ------------------------------------------------------------------------------------------------------
def job(kind, params):
    """Queue a panel job, wait for its end on the panel's event stream; the final Job. Infra when the panel refused."""
    try:
        while kind == "build" and build_slot_busy():
            time.sleep(limits.QUEUE_POLL_S)
        j = oasis.request("POST", "/api/jobs", {"kind": kind, "params": params, "after": "", "by": "cli", "agent": ""})
        jid = j["job"]["id"]
        say(f"панель: {jid} {kind} {params.get('scn') or params.get('log')}")
        oasis.wait(SimpleNamespace(id=jid))
        return oasis.request("GET", f"/api/jobs/{jid}")
    except (oasis.Refused, OSError, ValueError, KeyError) as e:
        raise Infra(f"панель: {kind} не выполнен ({e})")


def build_slot_busy():
    """build_gate's own two refusals read before asking (a build in this tree, BUILD_MAX_PARALLEL builds running):
    the train waits for a slot; a refusal that still comes is a real one."""
    running = oasis.api.builds_running()
    return len(running) >= limits.BUILD_MAX_PARALLEL or any(
        os.path.normcase(r.get("tree", "")) == os.path.normcase(TREE) for r in running)


def build(train_id, label):
    """(green, error lines, log) of a build of TREE's HEAD."""
    os.makedirs(BUILDS, exist_ok=True)
    log = f"{BUILDS}/{train_id}-{label}.log"
    j = job("build", {"tree": TREE, "log": log, "why": f"очередь {train_id} {label}"})
    if j["state"] in ("refused", "cancelled", "lost"):
        raise Infra(f"сборка {label}: {j['state']} {j['reason']}")
    try:
        with open(log, encoding="utf-8", errors="replace") as f:
            errors = oasis.api.parse_build_log(f.read())["errors"]
    except OSError:
        errors = []
    return j["state"] == "done", errors, log


def play(scn):
    """(run dir, verdict line) of one scenario on TREE's build; a run without result.txt is a FAIL (the editor died)."""
    j = job("scenario", {"tree": TREE, "scn": scn})
    if j["state"] in ("refused", "cancelled", "lost"):
        raise Infra(f"{scn}: {j['state']} {j['reason']}")
    run = j.get("run_dir", "")
    verdict = first_line(f"{run}/result.txt") if run else ""
    if not verdict:
        verdict = f"FAIL прогон без result.txt (задача {j['state']}: {j['reason'] or 'редактор не дошёл до конца'})"
    if run:
        scn_map.record(TREE, scn, run)
    return run, verdict


# ---- the base's verdicts (baseline.json: {dev sha: {"scenarios": {rel: verdict}, "tests": {suite: "FAIL"}}}) -------
# "tests" holds the failed suites of a recorded run (TestsResult names only the failed ones); without the key the
# base's tests were never run. A sha whose descendant is recorded is never asked again and is dropped on write.
def baseline():
    try:
        with open(Q.BASELINE, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def base_record(base):
    """The base's record, or that of a recorded ancestor that differs from it by tooling only (the lead's .claude
    commit moved dev: Q6), else {}."""
    bl = baseline()
    if base in bl:
        return bl[base]
    for rec_sha, rec in bl.items():
        if ancestor(TREE, rec_sha, base) and tooling_only(TREE, rec_sha, base):
            return rec
    return {}


def put_baseline(at, rec):
    bl = {k: v for k, v in baseline().items() if k != at and not ancestor(TREE, k, at)}
    bl[at] = rec
    tmp = Q.BASELINE + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(bl, f, ensure_ascii=False, indent=1)
    os.replace(tmp, Q.BASELINE)


# ---- units ----------------------------------------------------------------------------------------------------------
def settle(u, state, reason, run="", scn=""):
    """A unit leaves the queue (red / conflict); a red one goes back to its author through studio.py failed."""
    u = dict(Q.units().get(u["id"], u))
    u.update(state=state, reason=reason[:200], run=run, t_end=time.time())
    Q.put_unit(u)
    say(f"{u['id']} -> {state}: {reason}")
    if state == "red":
        subject = (u["scenarios"] or [scn])[0]
        studio("failed", u["code"], *([subject] if subject else []), reason[:200], *(["--run", run] if run else []))


def requeue(t, live):
    for uid in live:
        u = Q.units().get(uid)
        if u and u["state"] == "train" and u["train"] == t["id"]:
            u.update(state="queued", train="")
            Q.put_unit(u)


def changed(base, u):
    """Repo-relative files a unit changes over the base (its branches' own commits)."""
    files = set()
    for br, head in u["heads"].items():
        files |= set(out(TREE, "diff", "--name-only", f"{base}...{head}") or [])
    return files


def stack_refusal(base, u, live_units):
    """Q5: the unit's branches carry commits of another unlanded unit (a live unit, or a feature of pipeline.json still
    in flight) - it was built on top of somebody's unlanded work and would land it unreviewed."""
    others = {br for o in live_units if o["code"] != u["code"] for br in o["branches"]}
    for code, feat in features().items():
        if code != u["code"] and feat.get("stage") not in ("done", "dropped"):
            others |= {pk["branch"] for pk in feat.get("packages", {}).values()}
    # The packages of one feature share its contract commit: never foreign to each other. Stacking is directional:
    # X carries Y when their commits meet and X is not wholly inside Y (Y itself is the base of the stack, not stacked).
    theirs = {br: set(out(TREE, "rev-list", f"{base}..origin/{br}") or []) for br in sorted(others)}
    for head in u["heads"].values():
        mine = set(out(TREE, "rev-list", f"{base}..{head}") or [])
        for br, rng in theirs.items():
            hit = sorted(mine & rng)
            if hit and not mine <= rng:
                names = out(TREE, "log", "--no-walk", "--format=%h %s", *hit[:5]) or hit[:5]
                return (f"несёт {len(hit)} коммит(ов) непосаженной {br}: " + "; ".join(n[:70] for n in names) +
                        " — пересобери ветку над dev")
    return ""


# ---- the tree -------------------------------------------------------------------------------------------------------
def ensure_tree():
    if os.path.exists(TREE + "/.git"):
        return None
    if os.path.exists(TREE):
        return f"{TREE} есть, но это не git-дерево"
    say(f"дерево очереди {TREE}: worktree от {limits.TRUNK} и подмодули (один раз)")
    Q.git(REPO, "fetch", "origin", "--quiet")
    for args in (("-C", REPO, "worktree", "add", "--detach", TREE, limits.TRUNK),
                 ("-C", TREE, "submodule", "--quiet", "update", "--init", "--recursive")):
        r = subprocess.run(["git", *args], capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            return f"git {' '.join(args[2:4])}: {(r.stdout + r.stderr).strip()[-300:]}"
    return None


def goto(ref):
    """TREE's HEAD detached at ref, its submodules at ref's pointers (dev may move one between trains)."""
    must(TREE, "checkout", "-q", "--detach", ref)
    must(TREE, "submodule", "--quiet", "update", "--init", "--recursive")


def assemble(t_id, base, units, check=None):
    """TREE at base with the units merged in order (--no-ff, «queue: UNIT (TRAIN) BRANCH»), .claude equal to the base
    (agents cannot commit it; the lead commits it to dev). A unit that does not merge - or, with `check`, turns the
    check red - is rolled back. Returns (head, [(unit, why)])."""
    if sha(TREE, "MERGE_HEAD"):
        Q.git(TREE, "merge", "--abort")
    # A typechange (T) is a symlinked submodule's layout, not a change (the old land_dev.sh rule).
    dirty = [x for x in out(TREE, "diff", "--name-status", "HEAD", "--", ".", ":!.cache") or [] if not x.startswith("T")]
    if dirty:
        raise Infra(f"в {TREE} изменены файлы: {' '.join(x.split()[-1] for x in dirty[:5])}")
    goto(base)
    bad = []
    for u in units:
        before = must(TREE, "rev-parse", "HEAD")
        why = ""
        for br in u["branches"]:
            rc, text = Q.git(TREE, "merge", "-q", "--no-ff", "--no-edit", "-m", f"queue: {u['id']} ({t_id}) {br}",
                             u["heads"][br])
            if rc == 0:
                continue
            conflicted = out(TREE, "diff", "--name-only", "--diff-filter=U") or []
            if conflicted and all(f.startswith(".claude/") for f in conflicted):
                # A conflict only inside .claude is no conflict: .claude is taken from the base below anyway.
                Q.git(TREE, "restore", f"--source={base}", "--staged", "--worktree", "--", ".claude")
                if Q.git(TREE, "commit", "-q", "--no-edit")[0] == 0:
                    continue
            why = f"{br} не сливается над dev: " + (" ".join(conflicted[:8]) or text[-150:])
            break
        if not why and check:
            problems = check(base)
            why = "проверки: " + "; ".join(problems) if problems else ""
        if why:
            if sha(TREE, "MERGE_HEAD"):
                Q.git(TREE, "merge", "--abort")
            must(TREE, "checkout", "-q", "--detach", before)
            bad.append((u, why))
    if out(TREE, "diff", "--name-only", base, "HEAD", "--", ".claude"):
        must(TREE, "restore", f"--source={base}", "--staged", "--worktree", "--", ".claude")
        must(TREE, "commit", "-q", "-m", "chore: .claude equals dev")
    return must(TREE, "rev-parse", "HEAD"), bad


def checks(base):
    """The refusals the old land_dev.sh made before a build, on TREE's HEAD against the base."""
    problems = []
    links = [len([x for x in out(TREE, "ls-tree", "-r", ref) or [] if x.startswith("120000")]) for ref in (base, "HEAD")]
    if links[1] > links[0]:
        problems.append(f"{links[1] - links[0]} новых symlink (подмодуль закоммичен ссылкой?)")
    added = [x for x in out(TREE, "diff", base, "HEAD", "-U0", "--", "*.cpp", "*.hpp", "*.h") or [] if LEGACY.match(x)]
    if added:
        problems.append("добавлен Legacy/Compat код: " + " | ".join(x[1:80] for x in added[:3]))
    rc, text = run_py([f"{TREE}/scripts/Dev/arch_census.py"], TREE)
    if rc:
        problems.append("архитектурная перепись выросла: " + " | ".join(text.splitlines()[-3:]))
    rc, text = run_py([f"{TREE}/scripts/Dev/sources_sync.py", "--check"], TREE)
    if rc:
        problems.append("Sources.cmake расходится с деревом (python scripts/Dev/sources_sync.py): " +
                        " | ".join(text.splitlines()[-3:]))
    return problems


# ---- the train ------------------------------------------------------------------------------------------------------
def phase(t, name):
    t["phase"] = name
    Q.put_train(t)
    say(f"{t['id']}: {name}")


def still_live(t, live):
    """A unit withdrawn or ejected by the lead while its train runs ends the train; the rest are the next one."""
    gone = [uid for uid in live if Q.units().get(uid, {}).get("state") != "train"]
    if gone:
        for uid in gone:
            live.pop(uid)
        raise Eject(f"сняты во время поезда: {' '.join(gone)}")


def eject(t, live, uids, reason, run, scn=""):
    for uid in uids:
        settle(live.pop(uid), "red", reason, run, scn)
    t["ejected"] += list(uids)
    raise Eject(f"выброшены {' '.join(uids)}: {reason}")


def error_units(base, live, errors):
    """The units whose changed files the build's error lines name."""
    names = set()
    for line in errors:
        for m in ERROR_FILE.finditer(line.replace("\\", "/")):
            names.add(OBJECT_DIR.sub("/", m.group(0)).lower().lstrip("/"))
    hit = []
    for uid, u in live.items():
        files = [f.lower() for f in changed(base, u)]
        if any(n.endswith("/" + f) or n == f or f.endswith("/" + n) for n in names for f in files):
            hit.append(uid)
    return hit


def probe(t, uids, kind, what):
    """(red, run or log) of a subset of the train merged over the same base: its build, then only the red gate."""
    live = Q.units()
    head, bad = assemble(t["id"], t["base"], [live[u] for u in uids])
    if bad:
        raise Infra(f"половина {' '.join(uids)} не собралась в дерево: {bad[0][1]}")
    label = "+".join(uids)
    green, _, log = build(t["id"], label)
    if kind == "build" or not green:
        return not green, log
    if kind == "tests":
        res = queue_tests.run(TREE)
        if res["rc"] == 2:
            raise Infra(f"тесты половины {label} не запустились: {res['log']}")
        return bool(set(res["failed"]) & set(what)), res["log"]
    run, verdict = play(what)
    return not verdict.startswith("PASS"), run


def culprits(t, suspects, kind, what, run):
    """{unit: run} to eject among the suspects: halves over the same base. A build tries both halves (two independent
    compile errors); a test or scenario tries one, the other is red by elimination (bors' split)."""
    if len(suspects) == 1:
        return {suspects[0]: run}
    a, b = suspects[:len(suspects) // 2], suspects[len(suspects) // 2:]
    red_a, run_a = probe(t, a, kind, what)
    if kind != "build":
        return culprits(t, a, kind, what, run_a) if red_a else culprits(t, b, kind, what, run)
    red_b, run_b = probe(t, b, kind, what)
    if not red_a and not red_b:
        say(f"{t['id']}: сборка красная только вместе ({' '.join(a)} + {' '.join(b)}): выбрасывается вторая половина")
        return {u: run for u in b}
    found = {}
    if red_a:
        found.update(culprits(t, a, kind, what, run_a))
    if red_b:
        found.update(culprits(t, b, kind, what, run_b))
    return found


def bisect(t, live, suspects, kind, what, run, reason):
    phase(t, "bisect")
    suspects = [u for u in live if u in suspects] or list(live)
    found = culprits(t, suspects, kind, what, run)
    for uid, r in found.items():
        settle(live.pop(uid), "red", reason, r, what if kind == "scenario" else "")
    t["ejected"] += list(found)
    raise Eject(f"выброшены {' '.join(found)}: {reason}")


def probe_base(t, suites, scns):
    """D13: verdicts on the base nobody measured are measured on a base build, never guessed from older runs."""
    say(f"{t['id']}: база {t['base'][:9]} не измерена — сборка базы ({len(suites)} наборов, {len(scns)} сценариев)")
    assemble(t["id"], t["base"], [])
    green, errors, log = build(t["id"], "base")
    if not green:
        raise Infra(f"база {t['base'][:9]} не собирается: {(errors or [log])[0][:150]}")
    rec = dict(base_record(t["base"]))
    rec["scenarios"] = dict(rec.get("scenarios", {}))
    if suites:
        res = queue_tests.run(TREE)
        if res["rc"] == 2:
            raise Infra(f"тесты базы не запустились: {res['log']}")
        rec["tests"] = {s: "FAIL" for s in res["failed"]}
    for scn in scns:
        _, rec["scenarios"][scn] = play(scn)
    put_baseline(t["base"], rec)
    return rec


def play_order(scns):
    """The scenarios red in their latest train first, then the short ones (their last run's length)."""
    last = {}
    for tr in Q.trains():
        last.update(tr["results"])

    def length(r):
        try:
            return os.path.getmtime(f"{r['run']}/result.txt") - os.stat(r["run"]).st_ctime
        except (OSError, KeyError, TypeError):
            return float("inf")

    def key(scn):
        r = last.get(scn)
        return (0 if r and not r["verdict"].startswith("PASS") else 1, length(r) if r else float("inf"), scn)
    return sorted(scns, key=key)


def reach(t, live, scn, gates):
    """The units whose own change selects the scenario (scn_map over each branch alone)."""
    hit = []
    for uid, u in live.items():
        for head in u["heads"].values():
            if scn in scn_map.select(TREE, t["base"], head, u["scenarios"], gates)["scenarios"]:
                hit.append(uid)
                break
    return hit


def run_train(queued):
    now = time.time()
    t = {"id": time.strftime("t%y%m%d-%H%M%S"), "base": "", "units": [u["id"] for u in queued], "head": "",
         "phase": "merge", "build_log": "", "tests": {}, "selected": [], "results": {}, "ejected": [], "landed": [],
         "t_start": now, "t_end": 0.0, "verdict": ""}
    live = {}
    try:
        must(TREE, "fetch", "origin", "--prune", "--quiet")
        t["base"] = must(TREE, "rev-parse", limits.TRUNK)
        for u in queued:
            heads = {br: sha(TREE, f"origin/{br}") for br in u["branches"]}
            u.update(state="train", train=t["id"], heads=heads)
            Q.put_unit(u)
            live[u["id"]] = u
        phase(t, "merge")
        say(f"{t['id']}: база {t['base'][:9]}, единицы {' '.join(live)}")
        for uid, u in list(live.items()):
            lost = [br for br, h in u["heads"].items() if not h]
            why = f"нет на origin: {' '.join(lost)}" if lost else stack_refusal(t["base"], u, list(live.values()))
            if why:
                settle(live.pop(uid), "conflict", why)
        head, bad = assemble(t["id"], t["base"], list(live.values()))
        for u, why in bad:
            settle(live.pop(u["id"]), "conflict", why)
        if not live:
            raise Eject("в поезде не осталось единиц")
        phase(t, "checks")
        problems = checks(t["base"])
        if problems:
            say(f"{t['id']}: проверки красные ({'; '.join(problems)}) — по одной единице")
            head, bad = assemble(t["id"], t["base"], list(live.values()), check=checks)
            for u, why in bad:
                settle(live.pop(u["id"]), "red", why)
                t["ejected"].append(u["id"])
            if not live:
                raise Eject("проверки не прошла ни одна единица")
        t["head"] = head
        still_live(t, live)
        phase(t, "build")
        green, errors, t["build_log"] = build(t["id"], "head")
        if not green:
            hit = error_units(t["base"], live, errors) if len(live) > 1 else list(live)
            reason = "сборка красная: " + (errors[0][:150] if errors else t["build_log"])
            if len(hit) == 1:
                eject(t, live, hit, reason, t["build_log"])
            bisect(t, live, hit, "build", "", t["build_log"], reason)
        still_live(t, live)
        phase(t, "tests")
        t["tests"] = queue_tests.run(TREE)
        if t["tests"]["rc"] == 2:
            raise Infra(f"тесты не запустились: {t['tests']['log']}")
        base = base_record(t["base"])
        failed = sorted(t["tests"]["failed"])
        pending_suites = failed if failed and "tests" not in base else []
        new = [s for s in failed if "tests" in base and base["tests"].get(s) != "FAIL"]
        if new:
            bisect(t, live, list(live), "tests", new, t["tests"]["log"], f"тесты красные: {' '.join(new[:3])}")
        still_live(t, live)
        phase(t, "scenarios")
        gates = Q.gate_scenarios(TREE)
        own = sorted({s for u in live.values() for s in u["scenarios"]})
        sel = scn_map.select(TREE, t["base"], head, own, gates)
        t["selected"] = play_order(sel["scenarios"])
        say(f"{t['id']}: {sel['reason']}")
        pending = []
        for scn in t["selected"]:
            run, verdict = play(scn)
            t["results"][scn] = {"verdict": verdict, "run": run}
            Q.put_train(t)
            still_live(t, live)
            if verdict.startswith("PASS"):
                continue
            owners = [uid for uid, u in live.items() if scn in u["scenarios"]]
            was = base.get("scenarios", {}).get(scn, "")
            if owners or was.startswith("PASS"):
                gate_red(t, live, scn, owners, gates, run, verdict)
            elif not was:
                pending.append(scn)
        if pending or pending_suites:
            base = probe_base(t, pending_suites, pending)
            new = [s for s in pending_suites if base["tests"].get(s) != "FAIL"]
            if new:
                bisect(t, live, list(live), "tests", new, t["tests"]["log"], f"тесты красные: {' '.join(new[:3])}")
            for scn in pending:
                if base["scenarios"][scn].startswith("PASS"):
                    r = t["results"][scn]
                    gate_red(t, live, scn, [], gates, r["run"], r["verdict"])
            goto(t["head"])  # the very commit that was built and played lands, not a re-made merge of it
        still_live(t, live)
        land(t, live)
    except Eject as e:
        t["verdict"] = f"FAIL {e}"
    except Infra as e:
        t["verdict"] = f"FAIL {e}"
        say(f"{t['id']}: остановлен машиной: {e}")
    requeue(t, live)
    t.update(phase="done", t_end=time.time())
    Q.put_train(t)
    say(f"{t['id']}: {t['verdict']} ({(t['t_end'] - t['t_start']) / 60:.1f} мин)")
    return t


def gate_red(t, live, scn, owners, gates, run, verdict):
    reason = f"{scn}: {verdict[:150]}"
    suspects = owners or reach(t, live, scn, gates)
    if len(suspects) == 1:
        eject(t, live, suspects, reason, run, scn)
    bisect(t, live, suspects, "scenario", scn, run, reason)


# ---- land -----------------------------------------------------------------------------------------------------------
def land(t, live):
    """Push what was built and played as a fast-forward of dev; a dev moved by tooling only is merged in (Q6), any other
    move starts the train again. Then CODEMAP, the units' trees and branches (origin, REPO, TREE), studio.py landed."""
    phase(t, "land")
    while True:
        must(TREE, "fetch", "origin", "--quiet")
        dev = must(TREE, "rev-parse", limits.TRUNK)
        if not ancestor(TREE, dev, "HEAD"):
            if not tooling_only(TREE, t["base"], dev):
                raise Infra(f"dev сдвинут не очередью ({t['base'][:9]} -> {dev[:9]}): поезд заново над новым dev")
            if Q.git(TREE, "merge", "-q", "--no-ff", "-m", f"queue: dev moved by tooling during {t['id']}", dev)[0]:
                Q.git(TREE, "merge", "--abort")
                raise Infra(f"сдвиг dev {dev[:9]} (tooling) не сливается с поездом")
        rc, text = Q.git(TREE, "push", "-q", "origin", "HEAD:dev")
        if rc == 0:
            break
        Q.git(TREE, "fetch", "origin", "--quiet")
        if sha(TREE, limits.TRUNK) == dev:
            raise Infra(f"push dev отклонён: {text[-200:]}")  # not a race with a moving dev: a real refusal
    landed_at = must(TREE, "rev-parse", "HEAD")
    if run_py([f"{TREE}/.claude/tools/gen_codemap.py"], TREE)[0] == 0 and out(TREE, "diff", "--name-only", "--",
                                                                            ".claude/CODEMAP.md"):
        Q.git(TREE, "commit", "-q", "-m", f"chore(.claude): CODEMAP after {t['id']}", "--", ".claude/CODEMAP.md")
        rc, text = Q.git(TREE, "push", "-q", "origin", "HEAD:dev")
        if rc:
            goto(landed_at)
            say(f"{t['id']}: CODEMAP не отправлен ({text[-120:]}); его перепишет следующий поезд")
    # The new dev's verdicts: what this train played, the base's for what the map says the change cannot reach.
    rec = dict(base_record(t["base"]))
    rec["scenarios"] = {**rec.get("scenarios", {}), **{s: r["verdict"] for s, r in t["results"].items()}}
    rec["tests"] = {s: "FAIL" for s in t["tests"]["failed"]}
    put_baseline(must(TREE, "rev-parse", "HEAD"), rec)
    Q.git(REPO, "fetch", "origin", "--prune", "--quiet")
    same_repo = len({os.path.normcase(os.path.abspath(os.path.join(r, must(r, "rev-parse", "--git-common-dir"))))
                     for r in (REPO, TREE)}) == 1
    feats = features()
    for uid, u in list(live.items()):
        feat = feats.get(u["code"], {})
        pkgs = feat.get("packages", {})
        for letter in u["letters"]:
            tree = pkgs.get(letter, {}).get("tree", "")
            if tree and os.path.isdir(tree) and Q.git(REPO, "worktree", "remove", tree)[0]:
                say(f"{uid}: дерево {tree} не убрано (грязное) — ветка в нём останется локально")
        done = {x for v in Q.units().values() if v["code"] == u["code"] and v["state"] == "landed" for x in v["letters"]}
        whole = {L for L, pk in pkgs.items() if pk.get("state") != "dropped"} <= done | set(u["letters"])
        branches = list(u["branches"]) + ([feat["branch"]] if whole and feat.get("branch") else [])
        for br in branches:
            for repo in (REPO,) if same_repo else (REPO, TREE):
                _, problems = Q.archive_branch(repo, br)
                for p in problems:
                    say(f"{uid}: {p}")
        u = dict(Q.units()[uid])
        u.update(state="landed", t_end=time.time(), reason="")
        Q.put_unit(u)
        t["landed"].append(uid)
        say(f"{uid}: в dev {landed_at[:9]} за {(u['t_end'] - u['t_ready']) / 60:.0f} мин от «код готов»")
        if whole:
            studio("landed", u["code"])
        live.pop(uid)
    t["verdict"] = f"PASS {len(t['landed'])} единиц в dev {landed_at[:9]}"


# ---- the sweep ------------------------------------------------------------------------------------------------------
_left = set()  # branches the sweep could not take this process (a dirty tree holds them); listed once


def sweep():
    """D10: a task/int/land/studio-base/bisect branch - never the Mac's, a live unit's or a live run's - whose oldest
    commit outside dev is older than limits.STALE_BRANCH_H is archived (archive_branch). A branch of a feature still in
    flight drops that feature through studio.py drop, which archives all its branches."""
    rc, text = Q.git(REPO, "fetch", "origin", "--prune", "--quiet")
    if rc:
        say(f"подметание пропущено: fetch не прошёл ({text[-150:]})")
        return
    cut = time.time() - limits.STALE_BRANCH_H * 3600
    s = P.load()
    runs = {r.get("code", "") for r in P.live_runs(s).values()} - {""}
    feats = s["features"]
    # A queued or training unit holds its package branches and its feature's contract branch (land() archives that
    # one with the feature's last unit); a feature with a live unit is never dropped by age.
    live_codes = {u["code"] for u in Q.units().values() if u["state"] in LIVE}
    held = {br for u in Q.units().values() if u["state"] in LIVE for br in u["branches"]}
    held |= {feats[c]["branch"] for c in live_codes if feats.get(c, {}).get("branch")}
    trees, path = {}, ""
    for line in out(REPO, "worktree", "list", "--porcelain") or []:
        if line.startswith("worktree "):
            path = line[9:].strip()
        elif line.startswith("branch refs/heads/"):
            trees[line[18:].strip()] = path
    tips = {}
    for line in out(REPO, "for-each-ref", "--format=%(refname)\t%(committerdate:unix)", "refs/heads",
                    "refs/remotes/origin") or []:
        ref, when = line.split("\t")
        name = ref.split("/", 3)[3] if ref.startswith("refs/remotes/") else ref[len("refs/heads/"):]
        if name.startswith(SWEPT):
            tips[name] = max(tips.get(name, 0), int(when or 0))
    dropped = set()
    for name, tip in sorted(tips.items()):
        code = name.split("/", 1)[1]
        if (tip > cut or name in held or name in _left or Q.mac_branch(name)
                or any(code == c or code.startswith(c + "-") or c.startswith(code + "-") for c in runs)):
            continue
        ref = name if sha(REPO, name) else "origin/" + name
        ages = out(REPO, "log", "--format=%ct", f"{limits.TRUNK}..{ref}") or [str(tip)]
        if int(ages[-1]) > cut:
            continue
        owner = next((c for c, f in feats.items() if f.get("stage") not in ("done", "dropped") and (
            name == f.get("branch") or name in {pk.get("branch") for pk in f.get("packages", {}).values()})), "")
        if owner in live_codes:
            continue
        if owner:
            if owner not in dropped:
                dropped.add(owner)
                studio("drop", owner, "ветка старше суток без очереди")
            continue
        tree = trees.get(name, "")
        if tree and (not name.startswith("task/") or not os.path.normcase(tree).startswith(
                os.path.normcase(limits.WORKTREE_ROOT)) or Q.git(REPO, "worktree", "remove", tree)[0]):
            _left.add(name)
            say(f"подметание: {name} в дереве {tree} — оставлена (дерево занято или грязное)")
            continue
        tag, problems = Q.archive_branch(REPO, name)
        say(f"подметание: {name} -> {tag or 'удалена (в dev)'}" + (f"; {'; '.join(problems)}" if problems else ""))
        if problems:
            _left.add(name)


# ---- the process ----------------------------------------------------------------------------------------------------
def claim():
    with Q.locked():
        try:
            with open(PID, encoding="utf-8") as f:
                pid = int(f.read().strip() or 0)
        except (OSError, ValueError):
            pid = 0
        if pid and pid != os.getpid() and alive(pid):
            return f"лендер уже идёт (pid {pid}, {PID})"
        with open(PID, "w", encoding="utf-8") as f:
            f.write(str(os.getpid()))
    return None


def recover():
    """A train the process left mid-way (a crash, a reboot) ends as FAIL; its units are queued again."""
    for t in Q.trains():
        if not t["t_end"]:
            t.update(phase="done", t_end=time.time(), verdict="FAIL лендер остановлен посреди поезда")
            Q.put_train(t)
            requeue(t, t["units"])
            say(f"{t['id']}: брошен прошлым процессом — единицы снова в очереди")


def queued():
    return sorted((u for u in Q.units().values() if u["state"] == "queued"), key=lambda u: u["t_ready"])


def inputs(units):
    """What a train is made of: the dev tip and every queued branch's origin head."""
    Q.git(TREE, "fetch", "origin", "--prune", "--quiet")
    return " ".join([sha(TREE, limits.TRUNK)] + [f"{br}={sha(TREE, 'origin/' + br)}" for u in units for br in u["branches"]])


def serve(_args):
    refusal = claim()
    if refusal:
        print(f"[lander] {refusal}")
        return 2
    try:
        refusal = ensure_tree()
        if refusal:
            say(f"отказ: {refusal}")
            return 2
        if os.name == "nt":  # a train outlives the idle timeout; a sleeping PC hangs it (ratchet's rule, 12-01)
            import ctypes
            ctypes.windll.kernel32.SetThreadExecutionState(0x80000000 | 0x00000001)
        recover()
        say(f"лендер pid {os.getpid()}: дерево {TREE}, опрос {limits.QUEUE_POLL_S} с")
        stalled = ""
        while True:
            sweep()
            waiting = queued()
            if waiting:
                key = inputs(waiting)
                if key != stalled:
                    t = run_train(waiting)
                    stalled = key if not (t["verdict"].startswith("PASS") or t["ejected"] or t["landed"]) else ""
                    continue
            time.sleep(limits.QUEUE_POLL_S)
    finally:
        with Q.locked():
            if first_line(PID) == str(os.getpid()):
                os.remove(PID)


def status(_args):
    text = first_line(PID)
    pid = int(text) if text.isdigit() else 0
    print(f"лендер: {'pid ' + str(pid) + ' жив' if pid and alive(pid) else 'не идёт (python scripts/Dev/lander.py serve)'}")
    trains = Q.trains()
    now = time.time()
    run = next((t for t in reversed(trains) if not t["t_end"]), None)
    if run:
        print(f"поезд {run['id']}: фаза {run['phase']}, {(now - run['t_start']) / 60:.0f} мин, база {run['base'][:9]}, "
              f"единицы {' '.join(run['units'])}" + (f", сыграно {len(run['results'])}/{len(run['selected'])}"
                                                     if run["selected"] else ""))
    waiting = queued()
    for u in waiting:
        print(f"  queued {u['id']}: ждёт {(now - u['t_ready']) / 60:.0f} мин от «код готов»")
    if waiting:
        oldest = (now - waiting[0]["t_ready"]) / 3600
        print(f"старейшая ждёт {oldest:.1f} ч из limits.QUEUE_WAIT_H ({limits.QUEUE_WAIT_H} ч)" +
              (" — ПРЕВЫШЕНО: новые планы получают отказ" if oldest > limits.QUEUE_WAIT_H else ""))
    for t in trains[-5:]:
        if t["t_end"]:
            print(f"  {t['id']} {time.strftime('%m-%d %H:%M', time.localtime(t['t_start']))} "
                  f"{(t['t_end'] - t['t_start']) / 60:.0f} мин: {t['verdict'][:160]}")
    last = trains[-1] if trains else None
    if last and last["t_end"] and not (last["verdict"].startswith("PASS") or last["ejected"] or last["landed"]) \
            and waiting:
        print("поезд стоит: повтор, когда сдвинется dev или ветка в очереди (или после починки машины)")
    for u in sorted(Q.units().values(), key=lambda u: u["t_end"]):
        if u["state"] in ("red", "conflict") and now - u["t_end"] < limits.STALE_BRANCH_H * 3600:
            print(f"  {u['state']} {u['id']}: {u['reason']}" + (f"\n      {u['run']}" if u["run"] else ""))
    return 0


def eject_cmd(args):
    u = Q.units().get(args.unit)
    if not u or u["state"] not in LIVE:
        print(f"[lander] {args.unit}: нет живой единицы очереди")
        return 2
    settle(u, "red", f"снята лидом: {args.why}")
    print(f"[lander] {args.unit} -> red" + (f"; поезд {u['train']} остановится на следующей фазе" if u["train"] else ""))
    return 0


def main():
    ap = argparse.ArgumentParser(prog="scripts/Dev/lander.py", description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("serve").set_defaults(fn=serve)
    sub.add_parser("status").set_defaults(fn=status)
    e = sub.add_parser("eject")
    e.add_argument("unit")
    e.add_argument("why")
    e.set_defaults(fn=eject_cmd)
    args = ap.parse_args()
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
