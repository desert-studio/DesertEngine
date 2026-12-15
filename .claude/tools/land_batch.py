#!/usr/bin/env python3
"""land_batch — lands one batch for the lead: the deterministic steps the `lander` agent used to run (audit 12-08 Н4:
merge, build and the journal need no model; a model is needed only where a step fails).

  python .claude/tools/land_batch.py start LOG CODE [CODE...]
      studio.py merge CODES -> the one batch build of limits.LAND_TREE (asked of build_gate first, exactly as the hook
      asks it) -> studio.py built ok|fail -> studio.py ratchet -> prints the one Agent(acceptance) launch line.
  python .claude/tools/land_batch.py finish CODE [CODE...]
      every CODE must be recorded `studio.py passed` (stage land) -> scripts/Dev/land_dev.sh <land tree> <package
      branches> -> studio.py landed CODE.

The lead runs it with run_in_background: true and wakes at its exit. Exit 0 = the chain ran; 1 = a step failed (its
name and output tail are printed: that is where a model is needed); 2 = refused (usage, gate, stage).
"""
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import limits
import pipeline as P

for _stream in (sys.stdout, sys.stderr):
    _stream.reconfigure(encoding="utf-8")

LAND = limits.LAND_TREE
STUDIO = [sys.executable, os.path.join(HERE, "studio.py")]


def stop(rc, text):
    print("[land_batch] " + text)
    sys.exit(rc)


def run(name, argv, cwd=None):
    """Runs one step, its output to ours; a failed step stops the chain with its name."""
    print(f"[land_batch] {name}: {' '.join(argv)}", flush=True)
    rc = subprocess.run(argv, cwd=cwd).returncode
    if rc != 0:
        stop(1, f"{name} failed (rc {rc}) — the chain stops here; the output above names the cause.")


def gate(cmd):
    """build_gate decides on the build as if the lead had typed it: a deny stops the batch (no bypass of the gate)."""
    data = json.dumps({"hook_event_name": "PreToolUse", "tool_name": "Bash", "tool_input": {"command": cmd}, "cwd": LAND})
    r = subprocess.run([sys.executable, os.path.join(HERE, "build_gate.py")], input=data, capture_output=True,
                       text=True, encoding="utf-8", errors="replace")
    try:
        out = (json.loads(r.stdout) if r.stdout.strip() else {}).get("hookSpecificOutput") or {}
    except ValueError:
        return f"build_gate answered no JSON: {r.stdout[:200]} {r.stderr[:200]}"
    if out.get("permissionDecision") == "deny":
        return out.get("permissionDecisionReason")
    if out.get("additionalContext"):
        print(out["additionalContext"])
    return None


def start(log, codes):
    if any(P.load()["features"].get(c, {}).get("stage") != "build" for c in codes):  # a rerun after a red build or
        run("merge", STUDIO + ["merge", *codes])                                     # refused gate is merged already
    build = ["bash", f"{LAND}/.claude/tools/build_land.sh", LAND, log]
    forced = os.environ.get("BUILD_WHY")  # the gate reads BUILD_WHY from the command line it is shown
    why = gate((f'BUILD_WHY="{forced}" ' if forced else "") + " ".join(build))
    if why:
        stop(2, "the build is refused: " + why)
    print(f"[land_batch] build: {' '.join(build)}", flush=True)
    rc = subprocess.run(build).returncode
    subprocess.run(STUDIO + ["built", "ok" if rc == 0 else "fail", f"log {log}"])
    if rc != 0:
        stop(1, f"build red (rc {rc}, {log}): the first error's file:line goes to one fixer «ПОСАДКА: <что>» in {LAND}.")
    run("ratchet", STUDIO + ["ratchet", LAND])
    s = P.load()
    import studio
    scns = []
    for code in codes:
        scn, _ = studio.subject_of(s["features"][code])
        scns.append(f"{code}: {scn or 'дизайн не называет сценарий'}")
    batch = codes[0] if len(codes) == 1 else codes[0] + "-BATCH"
    print(f"[land_batch] green build of {' '.join(codes)}. Acceptance, one agent (limits.ACCEPTANCE_RUNS):")
    print(f'Agent(subagent_type: "acceptance", run_in_background: true, prompt: "You are agent {batch}-ACC. Tree {LAND}. '
          f'Play and judge: {"; ".join(scns)}. Record each code: studio.py passed <CODE> or studio.py failed <CODE> <line>.")')
    print(f"[land_batch] then: python .claude/tools/land_batch.py finish {' '.join(codes)}")


def finish(codes):
    s = P.load()
    branches = []
    for code in codes:
        feat = s["features"].get(code)
        if not feat:
            stop(2, f"{code}: no such feature in the pipeline")
        if feat["stage"] != "land":
            stop(2, f"{code}: stage {feat['stage']} — acceptance is not recorded (studio.py passed {code}); nothing lands "
                    "without it (audit Н4)")
        branches += [pk["branch"] for pk in feat["packages"].values() if pk["state"] != "dropped"]
    run("land_dev", ["bash", os.path.join(LAND, "scripts", "Dev", "land_dev.sh"), LAND, *branches], cwd=LAND)
    for code in codes:
        run("landed " + code, STUDIO + ["landed", code])
    print(f"[land_batch] landed: {' '.join(codes)}. Board rows are queued: studio.py board.")


def main():
    args = sys.argv[1:]
    if len(args) >= 3 and args[0] == "start":
        start(args[1], args[2:])
    elif len(args) >= 2 and args[0] == "finish":
        finish(args[1:])
    else:
        print(__doc__)
        sys.exit(2)


if __name__ == "__main__":
    main()
