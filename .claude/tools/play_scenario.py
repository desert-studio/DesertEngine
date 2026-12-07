#!/usr/bin/env python3
"""play_scenario.py <TREE> <SCENARIO.scn> [--hold] — the ONE way to check a feature live, on Mac and on Windows.

Owner 10-22: a card's spec is its scenario — Дано / Когда / Тогда, written BEFORE the code and committed at
<TREE>/Scenarios/<Subsystem>/<CODE>.scn. The same file is played on both machines (Mac agents, the Windows gate),
so a feature is proven the same way everywhere and the scenarios of every landed card are replayable later.

Line format (one step per line, `#` comments; the first comment is the title):
  Дано|Given  <DesertCtl args…>           setup step, run as `DesertCtl <args>` (shell quoting)
  Когда|When  <DesertCtl args…>           the action under test, same form
  Тогда|Then  <frame> <what it shows…>    capture the whole editor to <frame>.png
  Тогда-вид|Then-view <frame> <text…>     same, the 3D viewport only
  Когда-файл|When-file touch <path>      bump the file's mtime (path relative to the .deproj folder): an edit made
                                          outside the editor, picked up by the asset hot-reload poll
  Мерило|Measure                          the measuring mode from here on (`measure on`): frozen per-frame noise, the
                                          world and the camera step only inside `frames N`; every Тогда-вид then also
                                          writes <frame>.pfm (linear radiance, `shot-viewport --hdr`), and at the end
                                          a `profile-dump` puts one `gpu <System> <ms>` line per system into result.txt
  Порог <frame> <metric> <op> <number>    the number the run must hold: <metric> of the frame a `Тогда` line shot,
                                          measured after the last step by scripts/Dev/frames_metric.py (its docstring
                                          lists the metrics: mean, max, ref:, flicker:, profile:); <op> is one of
                                          < <= > >= == !=. Russian only: the ratchet counts these lines by this word.
  Проект|Project <x.deproj> [editor args…] BEFORE any step: the project the editor opens (UE's `UnrealEditor
                                          <x.uproject> <Map>`) and its launch args, e.g. `--scene Content/Scenes/A.desce`.
                                          The path is absolute, or relative to the tree, or to the tree's parent
                                          (a content project checked out beside the engine). Default: Projects/Desert.
                                          AFTER a step: the editor is quit (`quit 0`), its exit awaited, and a fresh one
                                          starts on the named project with a new control socket in the same run folder
                                          (editor.log continues; a `Мерило` already given is given again) - a scenario
                                          that shoots project A, acts, then shoots project B (ASSET-MIGRATE)

A fresh editor is started through run_capped (one GPU slot per machine, it queues), the steps run in order — no
sleeps: every DesertCtl reply means the step finished — the first refused step stops the run and shoots fail.png,
then the editor is quit. Output: <scratch>/<CODE>/frames/scn-<time>/ with every frame, index.txt (frame → what it
must show), result.txt, editor.log and a copy of the scenario; scn-latest points at it. The digest is ≤ 3 lines.
result.txt starts with PASS or FAIL; a `Порог` that does not hold (or cannot be measured) makes it FAIL and adds one
line each: `FAIL порог <frame> <metric> got <x> need <op> <number>`.
--hold leaves the editor running after a passing run for inspection (quit it yourself: DesertCtl --socket <s> quit 0).
"""
import hashlib
import operator
import os
import shlex
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
WIN = os.name == "nt"


def dev_config(tree):
    """The configuration the tree's dev pipeline builds: the host's row of scripts/Dev/dev_config.txt (_common.sh reads
    the same row as DEV_CONFIG). 11-23 FPS-MAC-2: a hard-coded Debug played a -O0 editor at 1-4 s a frame on Mac."""
    host = "Windows" if WIN else "Darwin"
    path = os.path.join(tree, "scripts", "Dev", "dev_config.txt")
    try:
        rows = [l.split() for l in open(path, encoding="utf-8") if l.strip() and not l.startswith("#")]
    except OSError:
        # A tree cut before FPS-MAC-2 (dev 9261e7d2d) has no dev_config.txt: its _common.sh builds build-Debug.ninja
        # by name. That is the tree's own configuration, read from its script; any other tree without the file is an error.
        common = os.path.join(tree, "scripts", "Dev", "_common.sh")
        try:
            text = open(common, encoding="utf-8").read()
        except OSError:
            sys.exit(f"SCENARIO: {path} and {common} are missing - the tree names no dev build configuration")
        if "dev_config.txt" not in text and "build-Debug.ninja" in text:
            print("SCENARIO: tree predates scripts/Dev/dev_config.txt - its _common.sh builds Debug", flush=True)
            return "Debug"
        sys.exit(f"SCENARIO: {path} is missing - the tree names no dev build configuration")
    for row in rows:
        if row[:1] == [host] and len(row) > 1:
            return row[1]
    sys.exit(f"SCENARIO: {path} has no row for {host}")
GIVEN = {"дано", "given", "когда", "when"}
THEN = {"тогда": "shot-window", "then": "shot-window", "тогда-вид": "shot-viewport", "then-view": "shot-viewport"}
THRESHOLD = {"порог"}
OPS = {"<": operator.lt, "<=": operator.le, ">": operator.gt, ">=": operator.ge, "==": operator.eq, "!=": operator.ne}
METRIC = os.path.join(REPO, "scripts", "Dev", "frames_metric.py")
FILESTEP = {"когда-файл", "when-file"}
MEASURE = {"мерило", "measure"}
PROJECT = {"проект", "project"}


def resolve_project(tree, rest):
    """The text after a `Проект` keyword -> ((deproj path, extra editor args), None), or (None, the reason)."""
    words = shlex.split(rest)
    if not words:
        return None, "«Проект» needs a .deproj path"
    for base in (tree, os.path.dirname(tree)):  # an absolute path ignores the base; never cwd (main tree -> "New Scene", 10-28)
        cand = os.path.abspath(os.path.join(base, os.path.expanduser(words[0])))
        if os.path.isfile(cand):
            return (cand, words[1:]), None
    return None, f"project {words[0]} found neither absolute, nor in {tree}, nor beside it"


def project_line(tree, lines):
    """The scenario's opening `Проект` line -> (deproj path, extra editor args), or None for Projects/Desert."""
    for raw in lines:
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        kw, _, rest = line.partition(" ")
        if kw.lower() not in PROJECT:
            return None  # a `Проект` after the first step switches the running editor: main() handles it
        named, why = resolve_project(tree, rest)
        if named is None:
            sys.exit(f"SCENARIO: {why}")
        return named
    return None


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        sys.exit(__doc__)
    tree, scn = os.path.abspath(args[0]), os.path.abspath(args[1])
    if os.path.commonpath([tree, scn]) != tree:
        # 10-28: a .scn from the agent's tree played against the main tree loaded nothing and still printed PASS.
        sys.exit(f"SCENARIO refused: {scn} is not inside the tree {tree} — pass the tree the scenario belongs to")
    hold = "--hold" in args[2:]
    code = os.path.splitext(os.path.basename(scn))[0]
    exe = ".exe" if WIN else ""
    # The newest built config: a Debug editor left from September silently failed six scenarios on 11-24.
    built = []
    for config in dict.fromkeys((dev_config(tree), "Debug", "Release")):
        pair = [os.path.join(tree, "build", "Bin", config, n + exe) for n in ("Editor", "DesertCtl")]
        if all(os.path.exists(f) for f in pair):
            built.append((os.path.getmtime(pair[0]), config, pair))
    if not built:
        sys.exit(f"SCENARIO {code}: no build/Bin/Debug or Release with both Editor and DesertCtl in {tree}")
    stamp, config, (editor, ctl) = max(built)
    print(f"SCENARIO {code}: {config} editor built {time.strftime('%Y-%m-%d %H:%M', time.localtime(stamp))}", flush=True)
    newest = subprocess.run(["git", "-C", tree, "log", "-1", "--format=%ct", "--", "*.cpp", "*.hpp"],
                            capture_output=True, text=True).stdout.strip()
    # A day of slack: code is often committed after the build that contains it.
    if newest and int(newest) - stamp > 86400:
        sys.exit(f"SCENARIO {code}: refused, the editor is over a day older than the tree's last C++ commit - rebuild it")
    lines = open(scn, encoding="utf-8").read().splitlines()
    # NET-SCENARIO-PLAY (11-25): a scenario with role lines (server / editor client / bot) is a network run, UE
    # Gauntlet's shape - played by the tree's own controller, same output (<scratch>/<CODE>/frames/scn-latest).
    if any(l.strip().partition(" ")[0].lower() in ("роль", "role") for l in lines):
        net = os.path.join(tree, "scripts", "Dev", "net_scenario.py")
        if not os.path.isfile(net):
            sys.exit(f"SCENARIO {code}: role lines need {net} - the tree predates NET-SCENARIO-PLAY")
        sys.exit(subprocess.call([sys.executable, net, tree, scn]))
    named = project_line(tree, lines)
    proj, launch = named if named else (os.path.join(tree, "Projects", "Desert", "Desert.deproj"), [])
    for need in (scn, editor, ctl, proj):
        if not os.path.exists(need):
            sys.exit(f"SCENARIO {code}: missing {need}")

    scratch = os.environ.get("DESERT_SCRATCH") or os.path.join(os.path.dirname(REPO), "DesertEngine-scratch")
    framesdir = os.path.join(scratch, code, "frames")
    out = os.path.join(framesdir, "scn-" + time.strftime("%m%d-%H%M%S"))
    os.makedirs(out)
    latest = os.path.join(framesdir, "scn-latest")
    try:
        if os.path.islink(latest):
            os.remove(latest)
        os.symlink(out, latest)
    except OSError:  # Windows without symlink rights: a pointer file instead
        with open(latest + ".txt", "w", encoding="utf-8") as f:
            f.write(out + "\n")
    with open(os.path.join(out, "scenario.scn"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")

    # one log for every editor of the run: a mid-run `Проект` starts the next editor writing after the last
    log = open(os.path.join(out, "editor.log"), "w", encoding="utf-8", errors="replace")
    env = dict(os.environ, DESERT_ROOT=tree, DESERT_SCENARIO="1")
    if hold:
        env["DESERT_TIME_CAP_S"] = "0"  # run_capped.sh's 30-min wall-clock cap (11-25) is for unattended runs
    ed = {"launches": 0}  # the running editor: its run_capped process and control socket

    def start_editor(project, extra):
        # 11-18: a long tree+code name passed the 104-byte sun_path limit and the editor died at start - a short
        # digest; the launch count keeps a switched-to editor off the socket file the quit one may still hold
        key = f"{tree}|{code}" + (f"|{ed['launches']}" if ed["launches"] else "")
        sock = os.path.join(tempfile.gettempdir(), "dscn-" + hashlib.sha1(key.encode()).hexdigest()[:12] + ".sock")
        if os.path.exists(sock):
            os.remove(sock)
        log.flush()
        ed["launches"] += 1
        ed["sock"] = sock
        ed["proc"] = subprocess.Popen([sys.executable, os.path.join(HERE, "run_capped.py"), editor, "--project", project,
                                       "--control-socket", sock, *extra], cwd=os.path.join(tree, "Editor"), env=env,
                                      stdout=log, stderr=subprocess.STDOUT)
        # run_capped may queue the editor for the GPU slot longer than DesertCtl's --wait: wait for the socket itself
        while not os.path.exists(sock) and ed["proc"].poll() is None:
            time.sleep(1)

    def desertctl(*a):
        proc, sock = ed["proc"], ed["sock"]
        # --wait covers the machine's one GPU slot: run_capped queues the editor until it is free
        # a step against a dead editor fails at once (the memory cap kills it; --wait would sit 2400 s per step, 10-28)
        if proc.poll() is not None:
            return False, [f"editor exited (rc {proc.returncode}) - see editor.log"]
        # 11-18: a pipe read only after exit filled up on a long reply and DesertCtl hung on write - output goes to a file
        cout = tempfile.TemporaryFile("w+", encoding="utf-8", errors="replace")
        # GRASS-T0 12-01: a burst step (FrameBurst.hpp) writes its series into the run folder itself
        c = subprocess.Popen([ctl, "--socket", sock, "--wait", "2400", *a], stdout=cout, stderr=subprocess.STDOUT,
                             env=dict(os.environ, DESERT_SHOT_DIR=out))
        # a wait-idle longer than the step cap (a Debug HLOD approximation build) keeps its own budget
        waited = int(a[1]) if len(a) > 1 and a[0] == "wait-idle" and a[1].isdigit() else 0
        deadline = time.time() + max(2700, waited + 300)
        while c.poll() is None:
            if proc.poll() is not None or time.time() > deadline:
                c.kill()
                c.wait()
                return False, [f"editor exited (rc {proc.returncode}) - see editor.log" if proc.poll() is not None
                               else "DesertCtl timed out"]
            time.sleep(1)
        cout.seek(0)
        return c.returncode == 0, cout.read().strip().splitlines() or [""]

    def quit_editor():
        """`quit 0` to the running editor and its exit awaited: None, or why it did not end."""
        ok, msg = desertctl("quit", "0")
        try:
            ed["proc"].wait(timeout=60)
        except subprocess.TimeoutExpired:
            return f"the editor did not exit within 60 s of `quit 0` ({msg[-1]})"
        return None

    start_editor(proj, launch)

    steps = frames = thens = dumps = 0
    fail = ""
    index = []
    thresholds = []  # (frame, metric, op, number as written)
    dump_at = {}     # frame -> profile-dump steps answered before it was shot: the dump a profile metric reads
    measuring = False  # a `Мерило` line ran: viewport shots also write their PFM, the run ends with a profile-dump
    for n, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        kw, _, rest = line.partition(" ")
        key = kw.lower()
        if key in THEN:
            thens += 1
        if fail:
            continue
        if key in PROJECT:
            if not (steps or frames):
                continue  # the opening project: the editor above was started on it
            named, why = resolve_project(tree, rest)
            if named is None:
                fail = f"line {n}: {why}"
                continue
            why = quit_editor()
            if why is None and ed["proc"].returncode != 0:  # a crash on the way out is not a clean switch
                why = f"the editor exited with rc {ed['proc'].returncode} after `quit 0` - see editor.log"
            if why:
                fail = f"line {n} ({kw} {rest}): {why}"
                continue
            proj, launch = named
            print(f"SCENARIO {code}: line {n} reopens the editor on {proj}", flush=True)
            log.write(f"[play_scenario] line {n}: editor quit, reopening on {proj} {' '.join(launch)}\n")
            start_editor(proj, launch)
            if measuring:  # «from here on»: the new editor measures as the quit one did
                ok, msg = desertctl("measure", "on")
                if not ok:
                    fail = f"line {n} ({kw}): measure on: {msg[-1]}"
            continue
        if key in THRESHOLD:
            words = rest.split()
            try:
                number = float(words[-1]) if len(words) >= 4 and words[-2] in OPS else None
            except ValueError:
                number = None
            if number is None:
                fail = f"line {n}: «{kw}» takes `<frame> <metric> <op> <number>`, <op> one of {' '.join(OPS)}"
            else:
                thresholds.append((words[0], " ".join(words[1:-2]), words[-2], words[-1]))
            continue
        if key in GIVEN:
            args = shlex.split(rest)
            # `Когда N frames render`: one DesertCtl `frames N`, answered after N presented frames (UE latent wait).
            if len(args) == 3 and args[0].isdigit() and args[1] in ("frame", "frames") and args[2] == "render":
                args = ["frames", args[0]]
            ok, msg = desertctl(*args)
            if not ok:
                fail = f"line {n} ({kw} {rest}): {msg[-1]}"
                continue
            dumps += args[0] == "profile-dump"
            # a reply the Тогда lines read (state, profile-dump) is kept in the run folder: line_NNN_<op>.txt
            if len(msg) > 1 or args[0] in ("state", "profile-dump", "properties"):
                with open(os.path.join(out, f"line_{n:03d}_{args[0].lstrip('-')}.txt"), "w", encoding="utf-8") as f:
                    f.write("\n".join(msg) + "\n")
        elif key in MEASURE:
            if rest.strip():
                fail = f"line {n}: «{kw}» takes nothing"
                continue
            ok, msg = desertctl("measure", "on")
            if not ok:
                fail = f"line {n} ({kw}): {msg[-1]}"
                continue
            measuring = True
        elif key in THEN:
            name, _, text = rest.strip().partition(" ")
            shot = os.path.join(out, name + ".png")
            hdr = ["--hdr"] if measuring and THEN[key] == "shot-viewport" else []
            # a frame a burst step already wrote is indexed as is, never shot again (GRASS-T0 12-01)
            ok, msg = (True, [""]) if os.path.isfile(shot) else desertctl(THEN[key], shot, *hdr)
            if not ok:
                fail = f"line {n} (shot {name}): {msg[-1]}"
                continue
            index.append(f"{name}.png\t{text.strip()}")
            dump_at[name] = dumps
            frames += 1
        elif key in FILESTEP:
            words = shlex.split(rest)
            if len(words) != 2 or words[0] != "touch":
                fail = f"line {n}: «{kw}» takes `touch <path relative to the .deproj folder>`"
                continue
            path = os.path.join(os.path.dirname(proj), words[1])
            if not os.path.isfile(path):
                fail = f"line {n}: {path} does not exist"
                continue
            stamp = max(time.time(), os.path.getmtime(path) + 2.0)  # a stamp the watcher must see as new
            os.utime(path, (stamp, stamp))
            time.sleep(1.5)  # > 2 x AssetHotReload poll interval (0.7 s): the poll is wall-clock, no ctl wait exists
        else:
            fail = f"line {n}: unknown keyword «{kw}» (Дано/Когда/Когда-файл/Мерило/Тогда/Тогда-вид/Порог)"
            continue
        steps += 1

    with open(os.path.join(out, "index.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(index) + "\n")
    if fail:
        desertctl("shot-window", os.path.join(out, "fail.png"))
    elif measuring:  # the run's GPU time per system, read into result.txt below
        ok, msg = desertctl("profile-dump")
        if not ok:
            fail = f"the measure's closing profile-dump: {msg[-1]}"
    if hold and not fail:
        print(f"SCENARIO {code}: held — editor PID {ed['proc'].pid}, socket {ed['sock']}; "
              f"quit: {ctl} --socket {ed['sock']} quit 0")
    elif quit_editor():
        ed["proc"].kill()
    log.close()
    with open(os.path.join(out, "editor.log"), encoding="utf-8", errors="replace") as f:
        lines = f.readlines()
    errs = sum(1 for l in lines if "error" in l.lower() or "assert" in l.lower())
    # a refused scene/prefab load leaves an empty view that still answers every step - the run proves nothing
    refused = next((l.strip() for l in lines if "NOTHING WAS LOADED" in l
                    or "Scene file does not exist" in l), None)
    if refused and not fail:
        fail = f"editor.log: {refused[:200]}"
    # Thresholds are judged on a run whose steps all answered: a refused step already is the FAIL, its frames are missing.
    broken = []
    for name, metric, op, need in ([] if fail else thresholds):
        if name not in dump_at:
            got = f"n/a (no `Тогда {name}` line shot this frame)"
        else:
            m = subprocess.run([sys.executable, METRIC, out, name, metric, "--dump", str(dump_at[name]), "--root", tree],
                               capture_output=True, text=True, encoding="utf-8", errors="replace")
            said = (m.stdout.strip() or m.stderr.strip() or f"frames_metric exited {m.returncode}").splitlines()[-1]
            try:
                value = float(said) if m.returncode == 0 else None
            except ValueError:
                value = None
            if value is not None and OPS[op](value, float(need)):
                continue
            got = said if value is not None else f"n/a ({said})"
        broken.append(f"FAIL порог {name} {metric} got {got} need {op} {need}")
    if fail:
        res = f"FAIL {fail}"
    elif broken:
        res = f"FAIL {len(broken)} of {len(thresholds)} thresholds not held"
    else:
        res = f"PASS {steps} steps, {frames}/{thens} frames, {len(thresholds)} thresholds held"
    res += f"; editor.log errors {errs}"
    gpu_lines = []
    if measuring and not fail:  # one `gpu <System> <ms>` per system of the closing dump (frames_metric's parser)
        sys.path.insert(0, os.path.dirname(METRIC))
        from frames_metric import gpu_systems, Refused
        try:
            gpu_lines = [f"gpu {system} {ms:.3f}" for system, ms in gpu_systems(os.path.join(out, "editor.log")).items()]
        except Refused as e:
            fail = res = f"FAIL the measure's GPU table: {e}"
    with open(os.path.join(out, "result.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join([res] + broken + gpu_lines) + "\n")
    print(f"SCENARIO {code}: {res}")
    for line in broken:
        print(f"  {line}")
    print(f"frames: {out}  (look at every one: index.txt says what each must show)")
    sys.exit(1 if fail or broken else 0)


def keep_awake():
    """A run must not meet a sleeping PC: 12-01 two water runs hung 74 and 143 min across a system sleep."""
    if os.name == "nt":
        import ctypes
        ctypes.windll.kernel32.SetThreadExecutionState(0x80000000 | 0x00000001)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED


if __name__ == "__main__":
    keep_awake()
    main()
