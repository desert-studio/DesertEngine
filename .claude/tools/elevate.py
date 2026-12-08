"""Run one command as administrator without a UAC prompt (owner 12-08: the lead elevates by itself).

  python .claude/tools/elevate.py [--cwd DIR] [--timeout SEC] -- COMMAND LINE...

How: the scheduled task DesertElevated (created once by C:/ProgramData/DesertElevate/install.cmd, one UAC click
by the owner) runs C:/ProgramData/DesertElevate/runner.ps1 with the highest privileges. This script queues the
command line, starts the task, waits for the result and prints the command's output; exit code = the command's.
The runner is writable by administrators only; the queue by the user.
Installers: pass the silent switch (msi: msiexec /i X.msi /qn; NVIDIA: -s; Inno: /VERYSILENT) - the task has no
visible desktop for a wizard. Git Bash: prefix MSYS_NO_PATHCONV=1 so /switches are not rewritten into paths.
"""
import os
import subprocess
import sys
import time

QUEUE = "C:/ProgramData/DesertElevate/queue"
TASK = "DesertElevated"


def main():
    if "--" not in sys.argv:
        print(__doc__)
        return 2
    i = sys.argv.index("--")
    opts, line = sys.argv[1:i], " ".join(sys.argv[i + 1:])
    timeout = int(opts[opts.index("--timeout") + 1]) if "--timeout" in opts else 600
    for name in ("out.txt", "rc.txt"):
        p = os.path.join(QUEUE, name)
        if os.path.exists(p):
            os.remove(p)
    if "--cwd" in opts:
        open(os.path.join(QUEUE, "cwd.txt"), "w").write(opts[opts.index("--cwd") + 1])
    open(os.path.join(QUEUE, "cmd.txt"), "w").write(line)
    r = subprocess.run(["schtasks", "/run", "/tn", TASK], capture_output=True, text=True, errors="replace")
    if r.returncode != 0:
        os.remove(os.path.join(QUEUE, "cmd.txt"))
        print("task DesertElevated is not installed: the owner runs C:/ProgramData/DesertElevate/install.cmd "
              "as administrator once")
        return 3
    rc_path = os.path.join(QUEUE, "rc.txt")
    deadline = time.time() + timeout
    while not os.path.exists(rc_path):
        if time.time() > deadline:
            print(f"no result after {timeout} s")
            return 4
        time.sleep(0.5)
    time.sleep(0.2)
    out = os.path.join(QUEUE, "out.txt")
    if os.path.exists(out):
        raw = open(out, "rb").read()  # the runner's PowerShell redirect writes UTF-16 LE with a BOM
        text = raw.decode("utf-16", errors="replace") if raw[:2] == b"\xff\xfe" else raw.decode("cp866", errors="replace")
        sys.stdout.buffer.write(text[-4000:].encode("utf-8", errors="replace"))
    return int(open(rc_path).read().strip() or 0)


if __name__ == "__main__":
    sys.exit(main())
