#!/usr/bin/env bash
# land_dev.sh <tree> <branch>... — land finished task branches into dev in one call (the lead's merge recipe).
# In <tree> (a clean worktree that no agent uses): fetch; a temporary branch from origin/dev; merge each origin/<branch>
# with --no-ff; .claude taken from origin/dev (agents cannot commit it); refuse symlinked submodules (ls-tree 120000)
# and added Legacy/Compat code, a stale Sources.cmake (sources_sync.py --check); configure + build Editor, DesertCtl and SceneMigrator (Debug, scripts/Dev/_common.sh); push to dev only as a fast-forward of the dev it was built on;
# regenerate CODEMAP; delete the landed remote branches.
# Exit 0 = landed. 1 = conflicts (merge left in progress in <tree>, listed). 2 = refused or build red (nothing pushed).
# Run it in the background: the build takes up to ~20 min. CI is not waited for.
set -u
[ $# -ge 2 ] || { sed -n 2,8p "$0"; exit 2; }
TREE="$1"; shift
HOLD="$(cd "$(dirname "$0")/../.." && pwd)/.claude/tools/gpu_hold.py"  # beside this copy of land_dev.sh (before the cd)
cd "$TREE" || exit 2
# Agent trees carry symlinked submodules (new_tree.sh): a typechange (T) is the tree's layout, not a change.
[ -z "$(git diff --name-status HEAD -- . ':!.cache' | grep -v '^T')" ] || { echo "land_dev: $TREE has modified tracked files"; exit 2; }
git fetch -q origin || { echo "land_dev: fetch failed"; exit 2; }
base=$(git rev-parse origin/dev)
tmp="land/$(date +%Y%m%d-%H%M%S)"
git switch -q -c "$tmp" "$base" || exit 2
for b in "$@"; do
    git rev-parse -q --verify "origin/$b" >/dev/null || { echo "land_dev: no origin/$b"; exit 2; }
    if ! git merge -q --no-ff --no-edit -m "merge: $b into dev" "origin/$b" >/dev/null 2>&1         && ! { [ -z "$(git diff --name-only --diff-filter=U | grep -v '^\.claude/')" ]                && git checkout -q "$base" -- .claude && git add -A .claude && git commit -q --no-edit; }; then
        # A conflict only inside .claude is no conflict: .claude is taken from dev below anyway.
        echo "land_dev: CONFLICTS merging $b (in progress on $tmp in $TREE):"
        git diff --name-only --diff-filter=U | head -15 | sed 's/^/  /'
        exit 1
    fi
done
if ! git diff --quiet "$base" HEAD -- .claude; then
    git checkout -q "$base" -- .claude && git commit -q -m "chore: .claude equals dev"
fi
links=$(git ls-tree -r HEAD | grep -c '^120000' || true)
links_base=$(git ls-tree -r "$base" | grep -c '^120000' || true)
[ "$links" -le "$links_base" ] || { echo "land_dev: $((links - links_base)) new symlink(s) in the tree (submodules committed as links?)"; exit 2; }
legacy=$(git diff "$base" HEAD -U0 -- '*.cpp' '*.hpp' '*.h' | grep -E '^\+.*\b(Legacy|Compat)[A-Za-z_]*\b' | head -5)
[ -z "$legacy" ] || { echo "land_dev: added Legacy/Compat code — not landing:"; echo "$legacy"; exit 2; }
# The merged tree's own build scripts: the preset and the build are the ones being landed.
# Singletons, content names in the engine, files over 2500 lines: the counts may only fall (skill desert-engine-architecture).
python3 "$TREE/scripts/Dev/arch_census.py" || { echo "land_dev: the architecture census rose — not landing"; exit 2; }
# The build reads explicit source lists (<dir>/Sources.cmake), never a glob: a list that differs from the merged tree
# would silently leave a file out of the build (or name a deleted one), so it refuses here.
python3 "$TREE/scripts/Dev/sources_sync.py" --check || { echo "land_dev: a Sources.cmake differs from the tree (run scripts/Dev/sources_sync.py) — not landing"; exit 2; }

source "$TREE/scripts/Dev/_common.sh"
LOG=$(dev_logdir land)
# A build and a GPU program never run together (12-16: this build started while a scenario played and the PC has
# fallen 9 times): hold the machine GPU lock for the configure and build, as a scenario holds it for its run.
GPU_PID=$(cat /proc/$$/winpid)
python3 "$HOLD" acquire "$GPU_PID" || { echo "land_dev: the GPU stayed busy, nothing pushed"; exit 2; }
trap 'python3 "$HOLD" release "$GPU_PID"' EXIT
dev_configure "$LOG" || { echo "land_dev: configure failed, nothing pushed"; exit 2; }
# DesertCtl and SceneMigrator too: a scenario drives the editor through DesertCtl, and a stale one refuses the
# verbs the landed branch added (11-19: 8 WP scenarios failed on wait-idle/spawn after the WP landing).
# DesertServer and DesertNetProbe too: the server links the Core closure only, and a file moved out of Core
# left it unlinkable on dev while the Editor stayed green (11-25: LandscapeTileFiles.cpp, BUILD-MOD-6L pass 1).
dev_build "$LOG/build.log" Editor DesertCtl SceneMigrator DesertServer DesertNetProbe ||
    { echo "land_dev: Editor/DesertCtl/SceneMigrator/DesertServer/DesertNetProbe build red, nothing pushed; log $LOG/build.log"; grep -m 15 -E "error" "$LOG/build.log"; exit 2; }
git fetch -q origin
[ "$(git rev-parse origin/dev)" = "$base" ] || { echo "land_dev: dev moved while building — re-run"; exit 2; }
git push -q origin "HEAD:dev" || { echo "land_dev: push refused"; exit 2; }
python3 .claude/tools/gen_codemap.py >/dev/null 2>&1 && ! git diff --quiet -- .claude/CODEMAP.md && \
    git commit -q -m "chore(.claude): CODEMAP after landing $*" -- .claude/CODEMAP.md && git push -q origin "HEAD:dev"
# The local branch goes too (it is in dev now): 12-16 the repo held 292 landed local branches.
# A branch still checked out in a worktree is refused by git and stays for that tree's removal.
for b in "$@"; do git push -q origin --delete "$b" 2>/dev/null; git branch -D -q "$b" 2>/dev/null; done
echo "land_dev: landed $* on dev at $(git rev-parse --short HEAD) (was $(git rev-parse --short "$base"))"
exit 0
