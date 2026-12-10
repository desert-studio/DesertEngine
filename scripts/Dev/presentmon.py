#!/usr/bin/env python3
"""presentmon.py PID|EXE [--seconds N] [--csv PATH] — how even are one running process's frames?

Records the process with PresentMon (console 2.x, winget Intel.PresentMon.Console) for N seconds from outside the
engine, then reads MsBetweenPresents (present-to-present time) of its busiest swap chain and prints
  presentmon_frames=F p50=.. p95=.. p99=.. max=.. ms  spikes_over_2x_median=K
PID records --process_id, anything else --process_name (a path is cut to its file name). It measures presents, not
passes: a pass's cost is Nsight's (skill desert-engine-debuggers). No administrator rights are needed for a
process of this account. Never point it at the editor while a scenario runs; Runtime is fine.
Exit code: 0 frames recorded, 1 no frames (wrong name, not presenting, not running), 2 PresentMon missing or failed.
"""
import argparse
import csv
import glob
import os
import shutil
import subprocess
import sys
import tempfile

SESSION = "DesertPresentMon"


def find_presentmon():
    candidates = [shutil.which("presentmon"), shutil.which("PresentMon")]
    for root in ("C:/Program Files/WinGet", os.path.join(os.environ.get("LOCALAPPDATA", ""), "Microsoft", "WinGet")):
        candidates.append(os.path.join(root, "Links", "presentmon.exe"))
        candidates += glob.glob(os.path.join(root, "Packages", "Intel.PresentMon.Console*", "presentmon*.exe"))
    for path in candidates:
        if path and os.path.isfile(path):
            return path
    return None


def percentile(sorted_values, q):
    """Nearest-rank percentile of an ascending list."""
    rank = max(1, -(-len(sorted_values) * q // 100))
    return sorted_values[int(rank) - 1]


def frame_times(path):
    """MsBetweenPresents of the swap chain with the most presents; the first row of a chain has no predecessor."""
    chains = {}
    with open(path, newline="", encoding="utf-8-sig") as f:
        for row in csv.DictReader(f):
            value = row.get("MsBetweenPresents", "NA")
            try:
                ms = float(value)
            except ValueError:
                continue
            if ms > 0.0:
                chains.setdefault((row.get("ProcessID"), row.get("SwapChainAddress")), []).append(ms)
    return max(chains.values(), key=len) if chains else []


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("target", help="process id, or exe name / path")
    ap.add_argument("--seconds", type=int, default=10)
    ap.add_argument("--csv", help="keep PresentMon's CSV here (default: a temp file, deleted)")
    args = ap.parse_args()

    tool = find_presentmon()
    if not tool:
        print("PresentMon not found: winget install Intel.PresentMon.Console")
        return 2
    select = (["--process_id", args.target] if args.target.isdigit()
              else ["--process_name", os.path.basename(args.target)])
    out = args.csv or os.path.join(tempfile.mkdtemp(prefix="presentmon_"), "frames.csv")
    cmd = [tool, *select, "--timed", str(args.seconds), "--terminate_after_timed", "--no_console_stats",
           "--output_file", out, "--session_name", SESSION, "--stop_existing_session"]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=args.seconds + 60)
    if proc.returncode != 0:
        tail = (proc.stderr + proc.stdout).strip().splitlines()[-3:]
        print("PresentMon failed (exit %d): %s" % (proc.returncode, " | ".join(tail)))
        return 2

    # PresentMon writes no CSV at all when the target never presented.
    times = sorted(frame_times(out)) if os.path.isfile(out) else []
    if not args.csv:
        if os.path.isfile(out):
            os.remove(out)
        os.rmdir(os.path.dirname(out))
    if not times:
        print("presentmon_frames=0 (no presents from %s in %d s: not running, not presenting, or another name)"
              % (args.target, args.seconds))
        return 1
    median = percentile(times, 50)
    spikes = sum(1 for t in times if t > 2.0 * median)
    print("presentmon_frames=%d p50=%.2f p95=%.2f p99=%.2f max=%.2f ms  spikes_over_2x_median=%d  (%s, %d s)"
          % (len(times), median, percentile(times, 95), percentile(times, 99), times[-1], spikes, args.target,
             args.seconds))
    return 0


if __name__ == "__main__":
    sys.exit(main())
