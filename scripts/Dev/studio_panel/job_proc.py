#!/usr/bin/env python3
"""studio_panel.job_proc - one panel job as its own process (design STUDIO-PANEL, Architecture 1).

The server writes <job dir>/argv.json {"argv", "env", "cwd", "scn": {"path", "text"} | null} and the first line of
out.log (the hook chain's verdict), then starts this script detached from itself. This process writes the derived
scenario (if any), runs argv with its output appended to out.log line by line, and writes <job dir>/rc at the end.
The server may stop and start again meanwhile: it finds the job by its pid and the rc file. Stdlib only - the server
imports `launch` from here, the job runs `main` as a script.
"""
import json
import os
import subprocess
import sys

ARGV = "argv.json"
LOG = "out.log"
RC = "rc"
PID = "pid"  # this process's pid, written first: the server finds a job it launched but did not journal as running
NO_START_RC = 127  # the shell's own code for "the command could not be started"


def launch(job_dir):
    """Starts `python job_proc.py <job_dir>` in its own process group, without a console window; returns its pid.
    Raises OSError when the process cannot be created (the caller turns it into the job's `failed` reason)."""
    argv = [sys.executable, "-u", os.path.abspath(__file__), job_dir]
    quiet = {"stdin": subprocess.DEVNULL, "stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL, "close_fds": True}
    if os.name == "nt":
        # a group of its own: `taskkill /PID <pid> /T` stops exactly this job's tree; no window over the owner's desktop,
        # and the hidden console is inherited by the job's own console programs (python, bash)
        flags = subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW
        return subprocess.Popen(argv, creationflags=flags, **quiet).pid
    return subprocess.Popen(argv, start_new_session=True, **quiet).pid


def read_pid(job_dir):
    """The pid a job process wrote at its start, 0 when it wrote none."""
    try:
        with open(os.path.join(job_dir, PID), encoding="utf-8") as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return 0


def write_rc(job_dir, rc):
    tmp = os.path.join(job_dir, RC + ".tmp")
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(f"{rc}\n")
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, os.path.join(job_dir, RC))  # the server never reads a half-written rc


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: job_proc.py <job dir>")
    job_dir = sys.argv[1]
    with open(os.path.join(job_dir, PID), "w", encoding="utf-8") as f:
        f.write(f"{os.getpid()}\n")
    with open(os.path.join(job_dir, ARGV), encoding="utf-8") as f:
        spec = json.load(f)
    log_path = os.path.join(job_dir, LOG)
    rc = NO_START_RC
    with open(log_path, "a", encoding="utf-8", errors="replace") as log:
        try:
            scn = spec.get("scn")
            if scn:
                with open(scn["path"], "w", encoding="utf-8") as f:
                    f.write(scn["text"])
                log.write(f"job_proc: derived scenario {scn['path']}\n")
            log.write(f"job_proc: {' '.join(spec['argv'])}\n")
            log.flush()  # the child appends through the same file: our buffer goes first
            proc = subprocess.Popen(spec["argv"], cwd=spec["cwd"], env=dict(os.environ, **spec["env"]),
                                    stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            rc = proc.wait()
        except OSError as e:
            log.write(f"job_proc: cannot start {spec['argv'][0]}: {e}\n")
    with open(log_path, "a", encoding="utf-8", errors="replace") as log:  # reopened: the child moved the end
        log.write(f"job_proc: rc {rc}\n")
    write_rc(job_dir, rc)


if __name__ == "__main__":
    main()
