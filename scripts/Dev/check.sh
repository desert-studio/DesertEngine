#!/bin/bash
# check.sh [<target>...]            — does this tree's branch compile (compile_check.sh: objects only, no link)?
# check.sh --suite <Suite> [...]    — build and run the named unit suites of this tree (suite.sh --dev-suites).
# The author's own loop: an engineer runs it in its worktree after every meaningful edit, before it commits.
# A build and a GPU program never run together on this machine, so the call holds the machine GPU lock
# (.claude/tools/gpu_hold.py) for its whole run, as land_dev.sh does: a scenario waits for it, it waits for a scenario.
# Exit 0 = green, 1 = red (first errors printed), 3 = the GPU stayed busy for CHECK_WAIT_S (default 480) - nothing ran;
# go on coding and call again, or hand in with "not compiled: GPU busy".
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOLD="$HERE/../../.claude/tools/gpu_hold.py"
PID=$(cat /proc/$$/winpid 2>/dev/null || echo $$)
python3 "$HOLD" acquire "$PID" "${CHECK_WAIT_S:-480}" > /dev/null || { echo "check: the GPU stayed busy ${CHECK_WAIT_S:-480} s - nothing compiled"; exit 3; }
trap 'python3 "$HOLD" release "$PID"' EXIT
if [ "${1:-}" = "--suite" ]; then
    shift
    bash "$HERE/suite.sh" --dev-suites "$@"
else
    bash "$HERE/compile_check.sh" "$@"
fi
