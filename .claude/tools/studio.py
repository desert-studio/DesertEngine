#!/usr/bin/env python3
"""studio ratchet TREE - play every scenario of the tree that has a `Порог` step (no agent).

The verdict goes to limits.STUDIO_HOME/ratchet-<head>.txt: a row as each scenario ends, the first line ИДЁТ until the
verdict; progress record `ratchet`; a run the PC slept through is a СОН row and is played again. Called by the Oasis
queue (`python scripts/Dev/oasis.py ratchet`), which holds the GPU lock; exit 0 green, 1 red, 2 refused.
The rest of the retired feature pipeline this file once drove is in .claude/archive.
"""
import glob
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import limits
import pipeline as P
import progress  # the progress record of `ratchet` (STUDIO-PANEL-UX)

for _stream in (sys.stdout, sys.stderr):
    _stream.reconfigure(encoding="utf-8")

HERE = os.path.dirname(os.path.abspath(__file__))


def refuse(text):
    print("[studio] ОТКАЗ: " + text)
    sys.exit(2)


def latest_run(code):
    """The scenario's latest run directory: the `scn-latest` symlink, or on Windows without symlink rights the
    `scn-latest.txt` pointer play_scenario.py writes instead (12-01: reading only the symlink made every Windows
    ratchet line «no result.txt»); "" when it never ran."""
    frames = f"{limits.SCRATCH}/{code}/frames"
    if os.path.isdir(f"{frames}/scn-latest"):
        return f"{frames}/scn-latest"
    try:
        with open(f"{frames}/scn-latest.txt", encoding="utf-8") as f:
            run = f.readline().strip()
    except OSError:
        return ""
    return run if os.path.isdir(run) else ""


def result_of(scn):
    """(first line of result.txt, its mtime) of the scenario's latest run; ("", 0) when it never ran."""
    run = latest_run(os.path.splitext(os.path.basename(scn))[0])
    path = f"{run}/result.txt"
    try:
        if not run:
            return "", 0
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.readline().strip(), os.path.getmtime(path)
    except OSError:
        return "", 0


RATCHET_RUNNING = "ИДЁТ"  # the first line of a ratchet file whose verdict is not written yet (a run in progress or cut)


def ratchet_path(land):
    _, head = P.git(land, "rev-parse", "--short=9", "HEAD")
    return f"{limits.STUDIO_HOME}/ratchet-{head}.txt"


def base_red(tree, scn):
    """The run folder of a red run of SCN played on the batch's dev base (a commit on origin/dev not older than the
    merge-base of TREE), or "" - the ratchet then counts the red as old, not as this batch's regression (12-16: four
    reds were triaged by hand against a dev build). Runs record their commit in tree.txt (play_scenario)."""
    _, base = P.git(tree, "merge-base", "HEAD", "origin/dev")
    base = base.strip()
    if not base:
        return ""
    stem = os.path.splitext(os.path.basename(scn))[0]
    scratch = os.environ.get("DESERT_SCRATCH") or os.path.join(os.path.dirname(limits.REPO), "DesertEngine-scratch")
    for run in sorted(glob.glob(os.path.join(scratch, stem, "frames", "scn-*")), reverse=True):
        try:
            with open(os.path.join(run, "tree.txt"), encoding="utf-8") as f:
                head = f.readline().split("\t")[1].strip()
            with open(os.path.join(run, "result.txt"), encoding="utf-8", errors="replace") as f:
                verdict = f.readline()
        except (OSError, IndexError):
            continue
        on_dev = P.git(tree, "merge-base", "--is-ancestor", head, "origin/dev")[0] == 0
        if on_dev and P.git(tree, "merge-base", "--is-ancestor", base, head)[0] == 0:
            return run.replace("\\", "/") if not verdict.startswith("PASS") else ""
    return ""


def cmd_ratchet(args):
    if len(args) != 1 or not os.path.isdir(os.path.join(args[0], "Scenarios")):
        refuse("studio.py ratchet TREE — дерево со сборкой и папкой Scenarios/")
    tree = os.path.abspath(args[0]).replace("\\", "/")
    scns = [p.replace("\\", "/") for p in sorted(glob.glob(f"{tree}/Scenarios/**/*.scn", recursive=True))
            if P.has_threshold(p)]
    # A closed complaint is committed: an uncommitted probe (a knock-out, a lead experiment) is no ratchet step.
    _, tracked = P.git(tree, "ls-files", "--", "Scenarios")
    tracked = {f"{tree}/{line.strip()}" for line in tracked.splitlines()}
    scns = [s for s in scns if s in tracked]
    # Owner 12-16: the ratchet guards what was green, nothing else. A scenario that never passed is an open complaint,
    # not a regression guard - playing it only costs hours; it blocks nothing, its own fix plays it.
    green = set()
    for past in glob.glob(f"{limits.STUDIO_HOME}/ratchet-*.txt"):
        with open(past, encoding="utf-8", errors="replace") as f:
            green |= {line.split("\t")[0] for line in f if "\tPASS" in line}
    scns = [s for s in scns if s[len(tree) + 1:] in green]
    # A knockout (-KO, -KO2 ...) is a hunt's diagnostic: it switches a mechanism off on purpose, so it guards nothing;
    # 12-16 it was 20 of the ratchet's 67 minutes.
    scns = [s for s in scns if not re.search(r"-KO\d*$", os.path.splitext(os.path.basename(s))[0])]
    # A scenario already played on this very build (an interrupted ratchet, a sleep) is not played again.
    bins = glob.glob(f"{tree}/build/Bin/*/*.exe") + glob.glob(f"{tree}/build/Bin/*/*.dll")
    built_at = max((os.path.getmtime(b) for b in bins), default=time.time())
    if os.name == "nt":  # the whole suite outlives the idle timeout; a sleeping PC hangs the run (12-01)
        import ctypes
        ctypes.windll.kernel32.SetThreadExecutionState(0x80000000 | 0x00000001)
    os.makedirs(limits.STUDIO_HOME, exist_ok=True)
    path = ratchet_path(tree)
    # The verdict line comes last; until then the first line says the ratchet runs, and every row is appended the
    # moment its scenario ends (12-16: 11 of 62 played, not one row on disk - neither the page nor the lead saw them).
    with open(path, "w", encoding="utf-8") as f:
        f.write(f"{RATCHET_RUNNING}: ратчет из {len(scns)} сценариев не окончен, ниже - сыгранные "
                f"(pid {os.getpid()})\n")
    rows, red = [], []

    def row(line):
        rows.append(line)
        with open(path, "a", encoding="utf-8") as f:
            f.write(line + "\n")

    outs = os.path.join(limits.SCRATCH, "ratchet-out")
    with progress.Record("ratchet", "ratchet " + os.path.basename(tree), tree=tree) as rec:
        rec.plan([s[len(tree) + 1:] for s in scns])
        awake_all = progress.awake_s()
        for k, scn in enumerate(scns, 1):
            rel = scn[len(tree) + 1:]
            rec.item(k, rel)
            res, when = result_of(scn)
            awake = slept = 0.0
            if when > built_at and "HANG" not in res:
                res += "  (уже сыграно на этой сборке)"
            else:
                # A run the PC slept through is played once more: its first pass is a СОН row, never a red (12-15: a
                # 29701 s sleep was a HANG red). The run's output goes to its log, its progress to its own record.
                log = os.path.join(outs, rel + ".log")
                os.makedirs(os.path.dirname(log), exist_ok=True)
                for attempt in (1, 2):
                    t0, a0 = time.time(), progress.awake_s()
                    with open(log, "w", encoding="utf-8") as out:
                        subprocess.run([sys.executable, os.path.join(HERE, "play_scenario.py"), tree, scn],
                                       stdout=out, stderr=subprocess.STDOUT)
                    awake = progress.awake_s() - a0
                    slept = max(0.0, time.time() - t0 - awake)
                    res, when = result_of(scn)
                    if when < t0:
                        res = f"FAIL прогон не оставил result.txt (редактор не стартовал?), вывод: {log}".replace("\\", "/")
                    if slept <= limits.SLEEP_GAP_S or attempt == 2:
                        break
                    row(f"{rel}\t{awake / 60:.1f} мин\tСОН проспано {slept:.0f} с, прогон повторён: {res}")
                    rec.item_done(rel, f"СОН проспано {slept:.0f} с: {res}", awake, slept)
                    rec.item(k, rel)
            if not res.startswith("PASS"):
                old = base_red(tree, scn)
                if old:  # 12-16: red on the batch's own dev base too - an old complaint, not this batch's regression
                    res += f"  (старый красный: на базе dev тоже {old})"
                else:
                    _, last = P.git(tree, "log", "-1", "--format=%h %s", "--", rel)
                    red.append(rel)
                    res += f"  <- последним сценарий менял: {last[:80]}"
            row(f"{rel}\t{awake / 60:.1f} мин\t{res}")
            rec.item_done(rel, res, awake, slept)
        minutes = (progress.awake_s() - awake_all) / 60
        batch = sorted(c for c, f in P.load()["features"].items() if f["stage"] in ("build", "accept"))
        head = (f"FAIL {len(red)}/{len(scns)}: {', '.join(red)}; не садятся: {' '.join(batch) or 'пачка без фич'}" if red
                else f"PASS {len(scns)} scenarios, {minutes:.1f} min")
        if minutes > limits.RATCHET_MINUTES:
            row(f"ДОЛГО: {minutes:.1f} мин > limits.RATCHET_MINUTES ({limits.RATCHET_MINUTES}) — набор сыгран целиком, "
                "сократи шаги самых долгих сценариев")
        tmp = path + ".tmp"  # the verdict replaces the running line in one atomic publish
        with open(tmp, "w", encoding="utf-8") as f:
            f.write("\n".join([head] + rows) + "\n")
        os.replace(tmp, path)
        rec.end("failed" if red else "done", 1 if red else 0, head)
    print(f"[studio] ратчет {head}\n  " + "\n  ".join((red and [r for r in rows if "\tPASS" not in r] or rows[-3:])[:12]) +
          f"\n  весь список: {path}")
    sys.exit(1 if red else 0)


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] != "ratchet":
        print(__doc__)
        sys.exit(2)
    cmd_ratchet(sys.argv[2:])
