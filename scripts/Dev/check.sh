#!/bin/bash
# check.sh [<target>...]            - does the tree you stand in compile (its compile_check.sh: objects only, no link)?
# check.sh --suite <Suite> [...]    - build and run the named unit suites of that tree (its suite.sh --dev-suites).
# The author's own loop: an engineer runs it from its worktree after every meaningful edit, before it commits. Always
# called by this path in the lead's repository (bash S:/DesertEngine/scripts/Dev/check.sh): a worktree cut from dev may
# not carry the file, and the tree checked is the git tree of the current directory, not the one the script lies in.
# A build and a GPU program never run together on this machine, so the call holds the machine GPU lock
# (.claude/tools/gpu_hold.py) for its whole run, as land_dev.sh does: a scenario waits for it, it waits for a scenario.
# Exit 0 = green, 1 = red (first errors printed), 2 = not inside a tree, 4 = the tree has no
# third-party sources (a source-only worktree: it compiles only after the lead merges it into a built tree), 3 = the GPU stayed busy for CHECK_WAIT_S
# (default 480) - nothing ran; go on coding and call again, or hand in with "not compiled: GPU busy".
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOLD="$HERE/../../.claude/tools/gpu_hold.py"
TREE="$(git rev-parse --show-toplevel 2>/dev/null)"
[ -n "$TREE" ] && [ -f "$TREE/scripts/Dev/compile_check.sh" ] || { echo "check: run it from inside an engine tree (cd <worktree>)"; exit 2; }
if git -C "$TREE" submodule status 2>/dev/null | grep -q '^-'; then
    echo "check: $TREE has no third-party sources (submodules not initialised) - it cannot be compiled here; say so in the hand-in"; exit 4
fi
PID=$(cat /proc/$$/winpid 2>/dev/null || echo $$)
python3 "$HOLD" acquire "$PID" "${CHECK_WAIT_S:-480}" > /dev/null || { echo "check: the GPU stayed busy ${CHECK_WAIT_S:-480} s - nothing compiled"; exit 3; }
trap 'python3 "$HOLD" release "$PID"' EXIT
# This repository's copy of the scripts works on that tree (DEV_TREE, _common.sh): the worktree's own copy may predate a fix.
export DEV_TREE="$TREE"
if [ "${1:-}" = "--suite" ]; then
    shift
    bash "$HERE/suite.sh" --dev-suites "$@"
else
    bash "$HERE/compile_check.sh" "$@"
fi
