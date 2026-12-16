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
A hang is instrumented, not guessed (audit 12-08): a step past its deadline, or an editor that does not open its socket
within limits.SCENARIO_START_S of starting, gets hang-stacks.txt and editor-hang.dmp (.claude/tools/hang_stacks.py,
Windows) in the run folder, named in result.txt; the hung editor is then stopped instead of waiting out more steps.
"""
import hashlib
import json
import operator
import re
import os
import shlex
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import limits
import progress  # the run's progress record (STUDIO-PANEL-UX): the panel reads the wait, the run folder, step k of n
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
def tree_metric(tree):  # the played tree measures with its own frames_metric: metrics land with the code that gates on them
    own = os.path.join(tree, "scripts", "Dev", "frames_metric.py")
    return own if os.path.isfile(own) else METRIC
FILESTEP = {"когда-файл", "when-file"}
MEASURE = {"мерило", "measure"}
PROJECT = {"проект", "project"}
CAPTURE = {"захват", "capture"}        # AUDIT-3 #8: `Захват N <scene.desce> X0 Y0 X1 Y1` - GPU capture + passdiff
VALIDATION = {"валидация", "validation"}  # AUDIT-3 #10: the run under Vulkan validation, `vuid <n>` in result.txt


def capture_run(tree, config, out, words):
    """`Захват N <scene> X0 Y0 X1 Y1`: after the editor closed, Runtime of the same tree plays <scene> under
    ngfx-capture for N consecutive frames, then ngfx.py passdiff of the first two writes passdiff-capture.txt (headed,
    the guard's instrument for a temporal defect) into the run folder. Returns the result.txt lines."""
    n, scene, region = int(words[0]), words[1], words[2:6]
    exe = os.path.join(tree, "build", "Bin", config, "Runtime" + (".exe" if WIN else ""))
    ng = os.path.join(limits.NSIGHT_HOST, "ngfx-capture" + (".exe" if WIN else ""))
    if not os.path.isfile(exe) or not os.path.isfile(ng):
        return [f"capture refused: {exe if not os.path.isfile(exe) else ng} does not exist"]
    proj = os.path.join(tree, "Projects", "Desert", "Desert.deproj")
    r = subprocess.run([ng, "--no-block-on-interfering-application", "--no-low-disk-space-check", "-e", exe, "--wd", tree,
                        "--capture-countdown-timer", str(limits.CAPTURE_COUNTDOWN_MS), "--terminate-after-capture",
                        "--no-hud", "--output-dir", out, "-o", "capture", "-n", str(n),
                        "--args", f"--project {proj} --scene {scene}"],
                       stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace")
    cap = os.path.join(out, "capture.ngfx-capture")
    if r.returncode != 0 or not os.path.isfile(cap):
        return [f"capture refused: ngfx-capture rc {r.returncode}: {(r.stdout + r.stderr).strip()[-200:]}"]
    ngfx = os.path.join(HERE, "ngfx.py")
    ps = subprocess.run([sys.executable, ngfx, "passes", cap], capture_output=True, text=True, errors="replace").stdout
    frames = sorted({int(m) for m in re.findall(r"^f(\d+) ", ps, re.M)})
    if len(frames) < 2:
        return [f"capture {cap}: fewer than 2 frames in the capture ({frames})"]
    pd = os.path.join(out, "passdiff-capture.txt")
    d = subprocess.run([sys.executable, ngfx, "passdiff", cap, str(frames[0]), str(frames[1]), "--region", *region,
                        "--out", pd], capture_output=True, text=True, errors="replace")
    return [f"capture {cap}", (d.stdout.strip().splitlines() or [f"passdiff rc {d.returncode}"])[-1]]


def newest_crash(tree, since):
    """AUDIT-3 #10: the crash report the editor wrote during this run, if any."""
    found = [os.path.join(dp, "crash.txt") for dp, _, fs in os.walk(os.path.join(tree, "Crashes")) if "crash.txt" in fs]
    found = [f for f in found if os.path.getmtime(f) >= since]
    return max(found, key=os.path.getmtime) if found else None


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
    jobs = os.path.abspath(os.path.join(limits.PANEL_HOME, "jobs"))  # a scenario the panel derived for one job (api.derived_scenario)
    if os.path.commonpath([tree, scn]) != tree and os.path.commonpath([jobs, scn]) != jobs:
        # 10-28: a .scn from the agent's tree played against the main tree loaded nothing and still printed PASS.
        sys.exit(f"SCENARIO refused: {scn} is not inside the tree {tree} — pass the tree the scenario belongs to")
    title = os.path.relpath(scn, tree) if os.path.commonpath([tree, scn]) == tree else os.path.basename(scn)
    # The run's one machine-readable progress: its wait, its run folder, step k of n. A refusal (sys.exit) or an
    # exception inside play() ends the record failed with its text; play() ends it itself on its way out.
    with progress.Record("scenario", title.replace("\\", "/"), tree=tree) as rec:
        play(rec, tree, scn, args[2:])


def play(rec, tree, scn, extra):
    """Plays @p scn against @p tree under its progress record @p rec and exits with the run's code."""
    hold = "--hold" in extra
    code = os.path.splitext(os.path.basename(scn))[0]
    # 12-15: two agents played an editor and a Runtime at once and the PC fell (0x50 at 18:07, 0x3B at 15:37 under
    # parallel editors): one GPU program on the machine, so a run waits for the one alive before it starts.
    sys.path.insert(0, HERE)
    from guard_shell import gpu_programs_running, process_names
    import atexit
    lock = limits.GPU_LOCK  # one machine, one lock: two waiters never both start; the panel reads the same path
    def drop_lock():  # 12-16: a waiter reading the owner's pid holds the file open; Windows refuses the remove (ratchet lost NEXTGEN-STABLE-GI)
        for _ in range(40):
            try:
                os.remove(lock)
                return
            except FileNotFoundError:
                return
            except PermissionError:
                time.sleep(0.25)
        os.remove(lock)
    waited = progress.awake_s()  # a sleep while waiting is no wait (12-15: a wall clock turned a sleep into a red)
    while True:
        try:
            fd = os.open(lock, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            os.write(fd, str(os.getpid()).encode())
            os.close(fd)
            others = gpu_programs_running()
            if not others:
                atexit.register(drop_lock)
                break
            drop_lock()  # a GPU program started outside a scenario: wait for it without holding the lock
            rec.wait(f"ждёт видеокарту: {', '.join(others)} вне прогона")
        except FileExistsError:
            try:
                owner = int(open(lock).read().strip() or 0)
            except (OSError, ValueError):
                owner = 0
            alive = owner and owner in process_names()
            if not alive and time.time() - os.path.getmtime(lock) > 30:
                drop_lock()  # its owner died (a crash, a kill) without its exit hook
                continue
            rec.wait(f"ждёт видеокарту: pid {owner}")
        if progress.awake_s() - waited > 1800:
            sys.exit(f"SCENARIO {code}: refused, another GPU program is still alive after 30 min - one at a time")
        time.sleep(15)
    if progress.awake_s() - waited > 1:
        print(f"SCENARIO {code}: waited {progress.awake_s() - waited:.0f} s for the GPU program alive before it", flush=True)
    rec.wait("редактор стартует")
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
        rc = subprocess.call([sys.executable, net, tree, scn])
        rec.end("done" if rc == 0 else "failed", rc, f"net_scenario.py rc {rc}")
        sys.exit(rc)
    named = project_line(tree, lines)
    proj, launch = named if named else (os.path.join(tree, "Projects", "Desert", "Desert.deproj"), [])
    for need in (scn, editor, ctl, proj):
        if not os.path.exists(need):
            sys.exit(f"SCENARIO {code}: missing {need}")

    scratch = os.environ.get("DESERT_SCRATCH") or os.path.join(os.path.dirname(REPO), "DesertEngine-scratch")
    framesdir = os.path.join(scratch, code, "frames")
    out = os.path.join(framesdir, "scn-" + time.strftime("%m%d-%H%M%S"))
    os.makedirs(out)
    rec.set(run_dir=out)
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
    # 12-16: the ratchet tells an old red (red on the batch's dev base too) from a regression by the run's own commit.
    head = subprocess.run(["git", "-C", tree, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    with open(os.path.join(out, "tree.txt"), "w", encoding="utf-8") as f:
        f.write(f"{tree}\t{head}\n")

    # one log for every editor of the run: a mid-run `Проект` starts the next editor writing after the last
    log = open(os.path.join(out, "editor.log"), "w", encoding="utf-8", errors="replace")
    pid_file = os.path.join(out, "editor.pid")
    env = dict(os.environ, DESERT_ROOT=tree, DESERT_SCENARIO="1", DESERT_PID_FILE=pid_file)
    validating = any(l.strip().split(" ")[0].lower() in VALIDATION for l in lines)
    capture_words = next((l.strip().split()[1:] for l in lines if l.strip().split(" ")[0].lower() in CAPTURE), None)
    if validating:
        env["DESERT_VULKAN_VALIDATION"] = "1"
    if hold:
        env["DESERT_TIME_CAP_S"] = "0"  # run_capped.sh's 30-min wall-clock cap (11-25) is for unattended runs
    # the running editor: its run_capped process and control socket; `started` is the wall time the first editor
    # itself started (newest_crash), the run's start until then
    ed = {"launches": 0, "started": time.time()}

    def start_editor(project, extra):
        # 11-18: a long tree+code name passed the 104-byte sun_path limit and the editor died at start - a short
        # digest; the launch count keeps a switched-to editor off the socket file the quit one may still hold
        key = f"{tree}|{code}" + (f"|{ed['launches']}" if ed["launches"] else "")
        sock = os.path.join(tempfile.gettempdir(), "dscn-" + hashlib.sha1(key.encode()).hexdigest()[:12] + ".sock")
        for stale in (sock, pid_file):
            if os.path.exists(stale):
                os.remove(stale)
        log.flush()
        ed["launches"] += 1
        ed["sock"] = sock
        ed["proc"] = subprocess.Popen([sys.executable, os.path.join(HERE, "run_capped.py"), editor, "--project", project,
                                       "--control-socket", sock, *extra], cwd=os.path.join(tree, "Editor"), env=env,
                                      stdout=log, stderr=subprocess.STDOUT)
        # run_capped may queue the editor for the GPU slot longer than DesertCtl's --wait: wait for the socket itself.
        # The start deadline runs from the editor's own start (its pid file), not from the wait in the GPU-slot queue,
        # in awake seconds.
        start_awake = None
        while not os.path.exists(sock) and ed["proc"].poll() is None:
            if start_awake is None and os.path.exists(pid_file):
                start_awake = progress.awake_s()
                if ed["launches"] == 1:
                    ed["started"] = time.time()
            if start_awake is not None and progress.awake_s() - start_awake > limits.SCENARIO_START_S:
                hang_dump(f"editor opened no control socket in limits.SCENARIO_START_S ({limits.SCENARIO_START_S} s)")
                break
            time.sleep(1)

    hang_notes = []

    def hang_dump(why):
        """Stacks of every editor thread and a small minidump, once per run; then the hung editor is stopped."""
        if hang_notes:
            return
        hang_notes.append(f"HANG {why}")
        try:
            pid = int(open(pid_file, encoding="utf-8").read().strip())
        except (OSError, ValueError):
            pid = 0
        if WIN and pid:
            stacks, dmp = os.path.join(out, "hang-stacks.txt"), os.path.join(out, "editor-hang.dmp")
            r = subprocess.run([sys.executable, os.path.join(HERE, "hang_stacks.py"), str(pid), "--out", stacks,
                                "--minidump", dmp], capture_output=True, text=True, encoding="utf-8", errors="replace")
            hang_notes.append(f"hang stacks: {stacks}; minidump: {dmp} ({(r.stdout or r.stderr).strip()[-160:]})")
        else:
            hang_notes.append("hang stacks: not taken (no editor pid" + ("" if WIN else "; Windows-only tool") + ")")
        ed["proc"].kill()  # the job object closes with run_capped and takes the editor with it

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
        # awake seconds: a sleep of the PC is no silence of the editor (12-15 GRASS-AA-ALL: a 29701 s sleep against a
        # 2700 s wall deadline was a HANG red while the editor still wrote its log)
        deadline = progress.awake_s() + max(2700, waited + 300)
        while c.poll() is None:
            if proc.poll() is not None or progress.awake_s() > deadline:
                c.kill()
                c.wait()
                if proc.poll() is None:
                    hang_dump(f"step `{' '.join(a)[:80]}` did not answer in {max(2700, waited + 300)} s")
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
    total = sum(1 for l in lines if l.strip() and not l.strip().startswith("#"))
    k = 0
    for n, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        k += 1
        kw, _, rest = line.partition(" ")
        key = kw.lower()
        if key in THEN:
            thens += 1
        if fail:
            continue
        rec.line(k, total, line)
        if key in VALIDATION:
            continue
        if key in CAPTURE:
            if len(rest.split()) != 6 or not rest.split()[0].isdigit() or int(rest.split()[0]) < 2:
                fail = f"line {n}: «{kw}» takes `<frames ≥ 2> <scene.desce> X0 Y0 X1 Y1`"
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
    broken, held, table = [], [], []  # owner 12-16: every number of every run, not just the broken ones
    for name, metric, op, need in ([] if fail else thresholds):
        if name not in dump_at:
            got = f"n/a (no `Тогда {name}` line shot this frame)"
        else:
            m = subprocess.run([sys.executable, tree_metric(tree), out, name, metric, "--dump", str(dump_at[name]), "--root", tree],
                               capture_output=True, text=True, encoding="utf-8", errors="replace")
            said = (m.stdout.strip() or m.stderr.strip() or f"frames_metric exited {m.returncode}").splitlines()[-1]
            try:
                value = float(said) if m.returncode == 0 else None
            except ValueError:
                value = None
            table.append({"frame": name, "metric": metric, "op": op, "need": float(need), "got": value,
                          "held": value is not None and OPS[op](value, float(need))})
            if table[-1]["held"]:
                held.append(f"ok порог {name} {metric} got {said} need {op} {need}")
                continue
            got = said if value is not None else f"n/a ({said})"
        broken.append(f"FAIL порог {name} {metric} got {got} need {op} {need}")
    if hang_notes and not fail:
        fail = hang_notes[0]
    if ed["proc"].returncode not in (0, None):
        crash = newest_crash(tree, ed["started"])
        hang_notes.append(f"crash: {crash}" if crash else f"editor rc {ed['proc'].returncode}: no Crashes/*/crash.txt written")
    if validating:
        hang_notes.append(f"vuid {sum(1 for l in lines if 'VUID-' in l)}")
    if capture_words and not fail:
        hang_notes += capture_run(tree, config, out, capture_words)
    if fail:
        res = f"FAIL {fail}"
    elif broken:
        res = f"FAIL {len(broken)} of {len(thresholds)} thresholds not held"
    else:
        res = f"PASS {steps} steps, {frames}/{thens} frames, {len(thresholds)} thresholds held"
    res += f"; editor.log errors {errs}"
    # wall time minus awake time since the record opened: the PC slept inside this run (the ratchet replays such a run)
    slept = (time.time() - rec.rec["t_start"]) - (progress.awake_s() - rec.rec["awake_start"])
    if slept > limits.SLEEP_GAP_S:
        res += f"; проспано {slept:.0f} с"
    gpu_lines = []
    if measuring and not fail:  # one `gpu <System> <ms>` per system of the closing dump (frames_metric's parser)
        sys.path.insert(0, os.path.dirname(METRIC))
        from frames_metric import gpu_systems, Refused
        try:
            gpu_lines = [f"gpu {system} {ms:.3f}" for system, ms in gpu_systems(os.path.join(out, "editor.log")).items()]
        except Refused as e:
            fail = res = f"FAIL the measure's GPU table: {e}"
    with open(os.path.join(out, "result.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join([res] + hang_notes + broken + held + gpu_lines) + "\n")
    with open(os.path.join(out, "thresholds.json"), "w", encoding="utf-8") as f:
        json.dump(table, f, ensure_ascii=False, indent=1)
    if broken:
        red_debug(tree, out, table, broken)
    print(f"SCENARIO {code}: {res}")
    for line in broken:
        print(f"  {line}")
    print(f"frames: {out}  (look at every one: index.txt says what each must show)")
    rec.end("failed" if fail or broken else "done", 1 if fail or broken else 0, res)
    sys.exit(1 if fail or broken else 0)


def red_debug(tree, out, table, broken):
    """Owner 12-16: a red run keeps what one fix pass needs, so nobody replays it to learn what moved. debug.md in the
    run folder: the broken thresholds, every threshold against the last green run of the same scenario (its
    thresholds.json), and frames_triage of this run against that green one (which frames changed, by how much)."""
    runs = os.path.dirname(out)
    green = None
    for d in sorted((d for d in os.listdir(runs) if d.startswith("scn-") and os.path.join(runs, d) != out), reverse=True):
        try:
            with open(os.path.join(runs, d, "result.txt"), encoding="utf-8", errors="replace") as f:
                if f.readline().startswith("PASS"):
                    green = os.path.join(runs, d)
                    break
        except OSError:
            continue
    lines = ["# Красный прогон: что поехало", "", "## Не выдержано", *[f"- {b}" for b in broken], ""]
    if not green:
        lines += ["## Последний зелёный прогон", "- нет ни одного зелёного прогона этого сценария в " + runs.replace("\\", "/")]
    else:
        lines += [f"## Против последнего зелёного: {green.replace(chr(92), '/')}", ""]
        try:
            with open(os.path.join(green, "thresholds.json"), encoding="utf-8") as f:
                was = {(t["frame"], t["metric"]): t["got"] for t in json.load(f)}
        except (OSError, ValueError):
            was = None
        if was is None:  # a green run from before 12-16: its numbers are measured now on its own frames
            was = {}
            for t in table:
                m = subprocess.run([sys.executable, tree_metric(tree), green, t["frame"], t["metric"], "--root", tree],
                                   capture_output=True, text=True, encoding="utf-8", errors="replace")
                try:
                    was[(t["frame"], t["metric"])] = float(m.stdout.strip().splitlines()[-1]) if m.returncode == 0 else None
                except (ValueError, IndexError):
                    was[(t["frame"], t["metric"])] = None
            lines.append("- у зелёного прогона нет thresholds.json (снят до 12-16): его числа посчитаны сейчас по его кадрам")
        for t in table:
            before = was.get((t["frame"], t["metric"])) if was else None
            mark = "ok" if t["held"] else "FAIL"
            lines.append(f"- {mark} {t['frame']} {t['metric']}: {t['got']} (зелёный: {before}) нужно {t['op']} {t['need']:g}")
        tri = subprocess.run([sys.executable, os.path.join(REPO, "scripts", "Dev", "frames_triage.py"), out, green],
                             capture_output=True, text=True, encoding="utf-8", errors="replace")
        look = [l for l in tri.stdout.splitlines() if "LOOK" in l]
        with open(os.path.join(out, "triage.txt"), "w", encoding="utf-8") as f:
            f.write(tri.stdout + tri.stderr)
        lines += ["", f"## Кадры против зелёного (frames_triage, весь вывод: triage.txt): {len(look)} изменились",
                  *[f"- {l.strip()}" for l in look[:40]]]
    with open(os.path.join(out, "debug.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")


def keep_awake():
    """A run must not meet a sleeping PC: 12-01 two water runs hung 74 and 143 min across a system sleep."""
    if os.name == "nt":
        import ctypes
        ctypes.windll.kernel32.SetThreadExecutionState(0x80000000 | 0x00000001)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED


if __name__ == "__main__":
    keep_awake()
    main()
