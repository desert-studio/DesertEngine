"""Hold the machine GPU lock (limits.GPU_LOCK) for a build outside Oasis: a build and a GPU program never run together.

  python gpu_hold.py acquire <pid> [wait_s]   wait (limits.GPU_HOLD_WAIT_S, or wait_s) until no scenario holds the lock
                                              and no GPU program is alive, then write <pid>
  python gpu_hold.py release <pid>   remove the lock if <pid> holds it

The lock protocol is play_scenario.py's: a lock whose owner pid is dead for > 30 s is stale. A scenario waiting on
this lock sees <pid> alive and waits; land_dev.sh passes its own shell pid and releases it in an EXIT trap
(12-16: land_dev built while AA-ONE played a scenario through Oasis).
Exit 0 = held / released. 1 = still busy after limits.GPU_HOLD_WAIT_S.
"""
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import limits  # noqa: E402
from guard_shell import gpu_programs_running, process_names  # noqa: E402

LOCK = limits.GPU_LOCK
POLL_S = 15


def owner():
    try:
        with open(LOCK, encoding="utf-8") as f:
            return int(f.read().strip() or 0)
    except (OSError, ValueError):
        return 0


def remove():
    for _ in range(40):  # a waiter reading the owner pid holds the file open on Windows
        try:
            os.remove(LOCK)
            return
        except FileNotFoundError:
            return
        except PermissionError:
            time.sleep(0.25)
    os.remove(LOCK)


def acquire(pid, wait_s=limits.GPU_HOLD_WAIT_S):
    t0 = time.monotonic()
    while True:
        try:
            fd = os.open(LOCK, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            os.write(fd, str(pid).encode())
            os.close(fd)
            others = gpu_programs_running()
            if not others:
                return 0
            remove()
            print(f"gpu_hold: waiting for {', '.join(others)}", flush=True)
        except FileExistsError:
            o = owner()
            if not (o and o in process_names()) and time.time() - os.path.getmtime(LOCK) > 30:
                remove()
                continue
            print(f"gpu_hold: waiting for pid {o}", flush=True)
        if time.monotonic() - t0 + POLL_S > wait_s:
            break
        time.sleep(POLL_S)
    print(f"gpu_hold: GPU still busy after {wait_s} s", flush=True)
    return 1


def release(pid):
    if owner() == pid:
        remove()
    return 0


if __name__ == "__main__":
    if len(sys.argv) not in (3, 4) or sys.argv[1] not in ("acquire", "release"):
        sys.exit(__doc__)
    if sys.argv[1] == "release":
        sys.exit(release(int(sys.argv[2])))
    sys.exit(acquire(int(sys.argv[2]), *(int(a) for a in sys.argv[3:])))
