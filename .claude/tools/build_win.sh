#!/bin/bash
# The Windows build of build_land.sh (BUILDPOOL-WIN 11-28): one pool build of <tree> in the machine's one home, then
# the scenario. Called only by build_land.sh, which exports BUILDPOOL_HOME (limits.BUILD_POOL_HOME); build_gate.py
# refuses a direct call. The job count, the OS priority and the memory admission are the pool's (pool.ini of the home):
# nothing here sets -j or a priority.
# usage: build_win.sh <tree> <log> [scn]     rc: 0 built (and played), 2 usage, 3 pool or build failed (reason in <log>)
[ $# -ge 2 ] || { echo "usage: build_win.sh <tree> <log> [scn]"; exit 2; }
scn="${3:-}"
# Native absolute paths (S:/x): the cd below must not move a relative log, and python3 is a Windows program.
log_dir="$(cd "$(dirname "$2")" 2>/dev/null && pwd -W)" || { echo "build_win: no directory for the log $2"; exit 3; }
log="$log_dir/$(basename "$2")"
here="$(cd "$(dirname "$0")" && pwd)"
fail() { echo "build_win: $*" | tee -a "$log"; echo "build rc=3 errors=0"; exit 3; }
: > "$log" || { echo "build_win: cannot write the log $log"; exit 3; }
[ -n "${BUILDPOOL_HOME:-}" ] || fail "BUILDPOOL_HOME is not set (build_land.sh exports limits.BUILD_POOL_HOME)"
cd "$1" || fail "no tree $1"
tree="$(pwd -W)"
[ -f scripts/Dev/pool.sh ] || fail "$tree has no scripts/Dev/pool.sh: the build cannot run through the pool"
# cmake and ninja of this machine are pip packages in the user scripts of the Python that runs the wrapper.
py_scripts="$(python3 -c 'import os, sysconfig; print(sysconfig.get_path("scripts", os.name + "_user"))' | tr -d '\r')"
[ -d "$py_scripts" ] && PATH="$(cygpath -u "$py_scripts"):$PATH"
command -v cmake >/dev/null || fail "cmake is not on PATH (pool.sh bootstraps the pool binary with it)"
mkdir -p "$BUILDPOOL_HOME" || fail "cannot create the pool home $BUILDPOOL_HOME"
# The versioned pool.ini is the one policy. A new home gets it; a home holding another one is refused, because the
# daemon reads pool.ini once at start: replacing it is a step taken with no build running, followed by a daemon stop.
if [ ! -f "$BUILDPOOL_HOME/pool.ini" ]; then
    cp "$here/pool.ini" "$BUILDPOOL_HOME/pool.ini" || fail "cannot put $here/pool.ini into $BUILDPOOL_HOME"
elif ! cmp -s "$here/pool.ini" "$BUILDPOOL_HOME/pool.ini"; then
    fail "$BUILDPOOL_HOME/pool.ini differs from $here/pool.ini (the policy in effect is not the versioned one); with no build running: cp $here/pool.ini $BUILDPOOL_HOME/pool.ini && bash scripts/Dev/pool.sh stop"
fi
label="$(basename "$tree") $(git rev-parse --short=12 HEAD 2>/dev/null)"
[ "${label##* }" != "" ] || fail "cannot read HEAD of $tree for the runs.tsv label"
# Runtime too (12-16: the owner judged AA in Runtime walk videos from a Runtime.exe a day older than the Editor).
# The configure inside BuildWindows.bat takes the environment's BUILDPOOL_HOME over the tree's cached private home.
bash scripts/Dev/pool.sh run --class lead --label "$label" -- \
    cmd //c "scripts\Windows\BuildWindows.bat ${DESERT_BUILD_CONFIG:-Development} --no-tests --no-analyze --project DesertHeaderTool --project Editor --project DesertCtl --project Runtime ${DESERT_EXTRA_PROJECTS:-}" \
    >> "$log" 2>&1   # launcher: DESERT_COMPILER_LAUNCHER in CMakeCache
rc=$?
# pool.sh says why it refused before it hands the shell to the build ("pool.sh: ..." on stderr, now in the log).
pool_error="$(grep -m1 '^pool.sh: ' "$log")"
[ -z "$pool_error" ] || fail "pool.sh run refused: $pool_error"
grep -qE '^FAILED:|error (C|LNK)[0-9]+' "$log" && [ $rc -eq 0 ] && rc=4   # the .bat drops ninja's exit code
echo "build rc=$rc errors=$(grep -c ' error ' "$log")"
[ $rc -eq 0 ] || exit 3
[ -n "$scn" ] || exit 0
run_log="$(dirname "$log")/run_$(basename "$scn" .scn).log"
python3 -u "$tree/.claude/tools/play_scenario.py" "$tree" "$scn" > "$run_log" 2>&1
tail -3 "$run_log" | cut -c1-160
if command -v nvidia-smi >/dev/null; then nvidia-smi --query-gpu=clocks.gr,pstate --format=csv,noheader; fi
exit 0   # the scenario's verdict is its log, not the build's rc (<log>.rc tells the gate the build was good)
