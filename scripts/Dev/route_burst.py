#!/usr/bin/env python3
"""route_burst - one tree's Development Runtime walked along a saved camera route, a frame series per AA method.

The QA burst (owner 12-17: the lead reproduces a finding on the judge's own frames): game frame N of every method and
every build is the same pose, so `frames_strip.py` shows a finding's box over consecutive frames beside DLSS.

  python scripts/Dev/oasis.py burst TREE OUT MODES [--route FILE] [--scene REL] [--count N]     (the only way to run it)
  route_burst.py TREE OUT MODES ...                                                        what the Oasis job runs

MODES: comma list of None,SMAA,FXAA,TAA,TSR,FSR,DLSS. Output: OUT/<MODE>/view_<n>.png (n from 0), OUT/<MODE>/stdout.log.
The route is a player controller (scripts/Dev/routes/*.lua) that replaces Content/Scripts/Examples/PlayerController.lua
in a STAGED copy of the tree's project: OUT/_stage is real directories of hard links to the tree's project files (the asset
registry's walk does not enter a junction: a junctioned Content gave 601 of 1238 assets and no sound class), the route in
place of that one file, and a junction only for DerivedDataCache; so the tree itself is never edited. The stage is
removed file by file and the junction with a plain rmdir (never recursively through it) when the run ends.

The run holds the machine GPU lock (gpu_hold.py), one Runtime at a time, each under run_capped.py's memory ceiling.
Exit 0 = every mode wrote COUNT frames. 1 = a mode failed (its stdout.log says why). 3 = the GPU stayed busy.
"""
import argparse
import os
import shutil
import subprocess
import sys
import _winapi

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.normpath(os.path.join(HERE, "..", "..", ".claude", "tools"))
PROJECT = "Projects/Desert"
CONTROLLER = "Content/Scripts/Examples/PlayerController.lua"
SHARED_DIRS = ("DerivedDataCache",)  # junctions to the tree's: the cooked data is shared, nothing walks it for assets
OWN_DIRS = ("Intermediate", "Saved")  # the run writes its own (the asset registry cache holds the walk of ITS content)
MODE_TIMEOUT_S = 1500  # a mode that does not finish in this time is a hang or a modal window: killed by pid, red

for _stream in (sys.stdout, sys.stderr):
    _stream.reconfigure(encoding="utf-8", errors="replace")


def stage_project(tree, out, route):
    """OUT/_stage/Projects/Desert: the tree's project with CONTROLLER replaced by `route`. Returns (deproj, undo) where
    undo is the list of (kind, path) made, in creation order."""
    src, dst = os.path.join(tree, PROJECT), os.path.join(out, "_stage", PROJECT)
    undo = []
    parts = CONTROLLER.split("/")

    def mirror(s, d, depth):
        os.makedirs(d, exist_ok=True)
        undo.append(("dir", d))
        for name in os.listdir(s):
            sp, dp = os.path.join(s, name), os.path.join(d, name)
            on_path = depth < len(parts) and name == parts[depth]
            if depth == 0 and name in OWN_DIRS:
                continue
            if depth == 0 and name in SHARED_DIRS:
                _winapi.CreateJunction(os.path.realpath(sp), dp)
                undo.append(("junction", dp))
            elif on_path and depth == len(parts) - 1:
                shutil.copyfile(route, dp)
                undo.append(("file", dp))
            elif os.path.isdir(sp):
                mirror(sp, dp, depth + 1 if on_path else len(parts))
            else:
                try:
                    os.link(sp, dp)
                except OSError:
                    shutil.copyfile(sp, dp)
                undo.append(("file", dp))

    mirror(src, dst, 0)
    if not os.path.isfile(os.path.join(dst, CONTROLLER)):
        raise SystemExit(f"route_burst: the tree's project has no {CONTROLLER} to replace")
    deproj = next(f for f in os.listdir(dst) if f.endswith(".deproj"))
    return os.path.join(dst, deproj), undo


def unstage(undo, out):
    for kind, path in reversed(undo):
        try:
            if kind == "file":
                os.remove(path)
            else:
                os.rmdir(path)  # a junction or an emptied directory: never recursive (a junction's target is the tree)
        except OSError as e:
            print(f"route_burst: could not remove {path}: {e}")
    stage = os.path.join(out, "_stage", PROJECT)
    for own in OWN_DIRS:  # written by the run itself, real directories with no link inside
        path = os.path.join(stage, own)
        if os.path.isdir(path) and os.path.realpath(path) == os.path.abspath(path):  # never through a link
            shutil.rmtree(path, ignore_errors=True)
    for d in (stage, os.path.join(out, "_stage", "Projects"), os.path.join(out, "_stage")):
        try:
            os.rmdir(d)
        except OSError:
            pass


def kill_tree(pid):
    subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"], capture_output=True)


def run_mode(runtime, deproj, args, mode, out):
    folder = os.path.join(out, mode)
    os.makedirs(folder, exist_ok=True)
    for old in os.listdir(folder):
        if old.startswith("view") and old.endswith(".png"):
            os.remove(os.path.join(folder, old))
    cmd = [sys.executable, os.path.join(TOOLS, "run_capped.py"), runtime, "--project", deproj, "--scene", args.scene,
           "--shot", os.path.join(folder, "view.png"), "--shot-frames", str(args.warmup), "--shot-count", str(args.count),
           "--shot-aa", mode, "--shot-step", "0.033333333", "--shot-hold", f"w,{args.warmup}"]
    with open(os.path.join(folder, "stdout.log"), "w", encoding="utf-8") as log:
        proc = subprocess.Popen(cmd, cwd=os.path.dirname(runtime), stdout=log, stderr=subprocess.STDOUT)
        try:
            rc = proc.wait(timeout=MODE_TIMEOUT_S)
        except subprocess.TimeoutExpired:
            kill_tree(proc.pid)
            rc = f"no end in {MODE_TIMEOUT_S} s (a hang or a modal window) - killed"
    frames = len([f for f in os.listdir(folder) if f.startswith("view_") and f.endswith(".png")])
    ok = rc == 0 and frames == args.count
    print(f"{'ok  ' if ok else 'FAIL'} {mode:<5} rc={rc} frames={frames}/{args.count}  {folder}", flush=True)
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("tree")
    ap.add_argument("out")
    ap.add_argument("modes")
    ap.add_argument("--route", default=os.path.join(HERE, "routes", "FIELD_Barn.PlayerController.lua"))
    ap.add_argument("--scene", default="Content/Scenes/FIELD_Barn.desce")
    ap.add_argument("--count", type=int, default=300)
    ap.add_argument("--warmup", type=int, default=60)
    args = ap.parse_args()
    tree, out = os.path.abspath(args.tree), os.path.abspath(args.out)
    runtime = os.path.join(tree, "build", "Bin", "Development", "Runtime.exe")
    for need in (runtime, args.route):
        if not os.path.isfile(need):
            raise SystemExit(f"route_burst: no {need}")
    os.makedirs(out, exist_ok=True)
    if os.path.exists(os.path.join(out, "_stage")):
        raise SystemExit(f"route_burst: {out}/_stage is left from an earlier run - remove its junctions with rmdir first")

    hold = [sys.executable, os.path.join(TOOLS, "gpu_hold.py")]
    pid = str(os.getpid())
    if subprocess.run(hold + ["acquire", pid, "3600"]).returncode != 0:
        print("route_burst: the GPU stayed busy - nothing ran")
        return 3
    deproj, undo = None, []
    try:
        deproj, undo = stage_project(tree, out, args.route)
        results = [run_mode(runtime, deproj, args, mode, out) for mode in args.modes.split(",")]
    finally:
        unstage(undo, out)
        subprocess.run(hold + ["release", pid])
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
