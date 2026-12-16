#!/bin/bash
# check.sh [<target>...]            - does the tree you stand in compile (compile_check.sh: objects only, no link)?
# check.sh --suite <Suite> [...]    - build and run the named unit suites of that tree (suite.sh --dev-suites).
# The author's own loop: an engineer runs it from its worktree after every meaningful edit, before it commits. Always
# called by this path in the lead's repository (bash S:/DesertEngine/scripts/Dev/check.sh): a worktree cut from dev may
# not carry the file, and the tree checked is the git tree of the current directory, not the one the script lies in.
#
# A tree with its third-party sources is compiled in place. A source-only worktree (no submodules: most task trees,
# a build tree each would not fit the disk) is compiled in the one check tree, <worktrees>/_CHECK: the tree as it
# stands - HEAD, tracked and untracked edits - is snapshotted into a commit, the check tree is switched to it (only the
# files that differ are rewritten, so the build is incremental) and its third-party directories are junctions to the
# main tree's checkouts. MSVC error paths are printed as paths of your tree. Nobody edits the check tree, and it is
# never removed with rm -rf (that would empty the main tree's third party through the junctions).
#
# A build and a GPU program never run together on this machine (a temporary rule, until the owner replaces the RAM),
# so the call holds the machine GPU lock (.claude/tools/gpu_hold.py) for its whole run, as land_dev.sh does: a scenario
# waits for it, it waits for a scenario. The lock also makes the check tree one user's at a time.
# Exit 0 = green, 1 = red (first errors printed), 2 = not inside a tree, 3 = the GPU stayed busy for CHECK_WAIT_S
# (default 480) - nothing ran; go on coding and call again, or hand in with "not compiled: GPU busy",
# 4 = the check tree could not be prepared (the reason is printed) - say so in the hand-in.
set -u -o pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# The main worktree's copy is the one that runs, whichever tree's copy was called: one version, and the check tree and
# the third-party checkouts are the main tree's.
MAIN="$(git -C "$HERE" worktree list --porcelain | sed -n '1s/^worktree //p')"
[ -n "$MAIN" ] || MAIN="$(cd "$HERE/../.." && pwd)"
if [ -f "$MAIN/scripts/Dev/check.sh" ] && [ ! "$MAIN/scripts/Dev/check.sh" -ef "${BASH_SOURCE[0]}" ]; then
    exec bash "$MAIN/scripts/Dev/check.sh" "$@"
fi
HERE="$MAIN/scripts/Dev"
HOLD="$MAIN/.claude/tools/gpu_hold.py"
TREE="$(git rev-parse --show-toplevel 2>/dev/null)"
[ -n "$TREE" ] && [ -f "$TREE/scripts/Dev/compile_check.sh" ] || { echo "check: run it from inside an engine tree (cd <worktree>)"; exit 2; }
CHECK_TREE="${CHECK_TREE:-$(dirname "$MAIN")/wt/_CHECK}"

junction() {  # a directory link: a junction on Windows (no privilege needed), a symlink elsewhere
    if command -v cygpath > /dev/null; then cmd //c mklink //J "$(cygpath -w "$1")" "$(cygpath -w "$2")" > /dev/null
    else ln -s "$2" "$1"; fi
}

# snapshot: a commit of $TREE as it stands, made through a copy of its index; the tree and its branch are not touched.
snapshot() {
    local idx tree
    idx="$(mktemp)" || return 1
    (cd "$TREE" && cp "$(git rev-parse --git-path index)" "$idx") || return 1
    GIT_INDEX_FILE="$idx" git -C "$TREE" add -A > /dev/null 2>&1 || { rm -f "$idx"; return 1; }
    tree="$(GIT_INDEX_FILE="$idx" git -C "$TREE" write-tree)" || { rm -f "$idx"; return 1; }
    rm -f "$idx"
    git -C "$TREE" commit-tree "$tree" -p HEAD -m "check.sh snapshot of $TREE"
}

# third_party: every submodule the snapshot pins is the main tree's checkout at that very commit (a junction; a checkout
# at another commit would compile the wrong sources and is refused), and so is the main tree's untracked third party.
third_party() {
    local sha p have d n
    while read -r sha p; do
        have=""; [ -e "$MAIN/$p/.git" ] && have="$(git -C "$MAIN/$p" rev-parse HEAD 2>/dev/null)"
        [ "$have" = "$sha" ] || { echo "check: $p is pinned at ${sha:0:9} in your tree and the main tree holds ${have:0:9} - not compiled"; return 1; }
        [ -L "$CHECK_TREE/$p" ] && continue
        rmdir "$CHECK_TREE/$p" 2> /dev/null
        junction "$CHECK_TREE/$p" "$MAIN/$p" || { echo "check: no junction $CHECK_TREE/$p"; return 1; }
    done < <(git -C "$CHECK_TREE" ls-tree -r HEAD | awk '$2 == "commit" { print $3, $4 }')
    for d in "$MAIN"/ThirdParty/*/; do
        n="$(basename "$d")"
        [ -e "$CHECK_TREE/ThirdParty/$n" ] || junction "$CHECK_TREE/ThirdParty/$n" "$MAIN/ThirdParty/$n" || return 1
    done
}

prepare_check_tree() {
    local snap
    snap="$(snapshot)" && [ -n "$snap" ] || { echo "check: could not snapshot $TREE"; return 1; }
    if [ -e "$CHECK_TREE/.git" ]; then
        git -C "$CHECK_TREE" checkout -q -f --detach "$snap" || { echo "check: $CHECK_TREE could not switch to the snapshot"; return 1; }
    else
        git -C "$MAIN" worktree add -q --detach "$CHECK_TREE" "$snap" || { echo "check: could not create $CHECK_TREE"; return 1; }
    fi
    third_party
}

PID=$(cat /proc/$$/winpid 2>/dev/null || echo $$)
python3 "$HOLD" acquire "$PID" "${CHECK_WAIT_S:-480}" > /dev/null || { echo "check: the GPU stayed busy ${CHECK_WAIT_S:-480} s - nothing compiled"; exit 3; }
trap 'python3 "$HOLD" release "$PID"' EXIT

RUN="$TREE"
if git -C "$TREE" submodule status 2>/dev/null | grep -q '^-'; then
    prepare_check_tree || exit 4
    RUN="$CHECK_TREE"
fi
# This repository's copy of the scripts works on that tree (DEV_TREE, _common.sh): its own copy may predate a fix.
export DEV_TREE="$RUN"
own_paths() {  # the check tree's source paths in compiler output (backslashes) become the caller's; log paths stay
    [ "$RUN" = "$TREE" ] && { cat; return; }
    command -v cygpath > /dev/null || { A="$RUN" C="$TREE" awk 'BEGIN { a = ENVIRON["A"]; c = ENVIRON["C"] } { gsub(a "/(Desert|Editor|Runtime|Server|Tools)/", c "/&"); print }'; return; }
    A="$(cygpath -w "$RUN")" C="$(cygpath -w "$TREE")" awk \
        'BEGIN { a = ENVIRON["A"]; c = ENVIRON["C"] } { out = ""; while ((i = index($0, a)) > 0) { out = out substr($0, 1, i - 1) c; $0 = substr($0, i + length(a)) } print out $0 }'
}
if [ "${1:-}" = "--suite" ]; then
    shift
    bash "$HERE/suite.sh" --dev-suites "$@" 2>&1 | own_paths
else
    bash "$HERE/compile_check.sh" "$@" 2>&1 | own_paths
fi
[ $? -eq 0 ] || exit 1  # whatever the tool's own code: red is 1 here, 2-4 mean "nothing was checked"
