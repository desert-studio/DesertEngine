#!/bin/bash
# The one build entry (owner 2026-11-05; called by the Oasis queue: python scripts/Dev/oasis.py build): one build per batch of merged task branches in the
# land tree. build_gate.py decides whether this call may run; this script runs it and leaves <log>.rc for the gate.
# usage: build_land.sh <land tree> <log> [scn]
[ $# -ge 2 ] || { echo "usage: build_land.sh <land tree> <log> [scn]"; exit 2; }
rm -f "$2.rc"
# The build's progress record (.claude/tools/progress.py): build_gate asks it whether a build runs, the panel shows it.
# Its writer is this shell (its Windows pid on Git Bash, so the record dies with it); it ends with the script's code.
TOOLS="$(cd "$(dirname "$0")" && pwd)"
REC="$(python3 "$TOOLS/progress.py" open build "сборка $(basename "$1")" --tree "$1" --log "$2" \
  --pid "$(cat /proc/$$/winpid 2>/dev/null || echo $$)" | tr -d '\r')"
[ -n "$REC" ] || { echo "build_land: the progress record did not open (.claude/tools/progress.py)"; exit 2; }
trap 'rc=$?; python3 "$TOOLS/progress.py" end "$REC" "$rc"' EXIT
# The architecture ratchet (skill desert-engine-architecture) before the batch spends an hour of compile time.
python3 "$1/scripts/Dev/arch_census.py" || { echo "build_land: the architecture census rose"; exit 2; }
# The source lists are written from git, never by hand (12-04: a package added a .cpp, the list missed it, the link
# failed after 20 minutes). Rewrite them before the configure and commit the change in the land tree.
(cd "$1" && python3 scripts/Dev/sources_sync.py && { git diff --quiet -- "*Sources.cmake" || git commit -q -m "build: source lists follow the tree (sources_sync)" -- "*Sources.cmake"; }) \
  || { echo "build_land: sources_sync failed"; exit 2; }
export DESERT_NINJA_ARGS="-k 0"   # one build shows every compile error of the batch, not the first one
# BUILDPOOL-WIN 11-28: every tree builds through the machine's ONE pool home (one daemon, one memory budget, one ccache);
# the configure takes the environment's home over a tree's cached private one.
BUILDPOOL_HOME="$(cd "$TOOLS" && python3 -c "import limits; print(limits.BUILD_POOL_HOME)" | tr -d '\r')"
[ -n "$BUILDPOOL_HOME" ] || { echo "build_land: limits.BUILD_POOL_HOME is not readable"; exit 2; }
export BUILDPOOL_HOME
# play_scenario.py needs Editor and DesertCtl in build/Bin, and a network scenario also DesertServer and DesertNetProbe
# (11-26: a stale server spoke protocol 7 to an Editor on 8, and WP-FAR-15 never joined), and its `Мир` step WorldCook
# (scripts/Dev/net_scenario.py cooks the scene before the first role; 12-01 Mac: both NET scenarios FAILed on it).
# SceneMigrator: a merge that raises a format raises the files on the machine that owns them (12-01: Windows raised
# TXAS 5, the Mac-only WP_Protocol HLOD textures stayed at 4 and the HLOD build refused them).
# WorldGen: the WP stress world (WP-STRESS-FLY) is generated on the Mac, which owns WP.
if [ "$(uname)" = Darwin ]; then bash ~/.claude/tools/build_quiet.sh "$1" "$2" Editor DesertCtl DesertServer DesertNetProbe WorldCook SceneMigrator WorldGen
else bash "$TOOLS/build_win.sh" "$@"; fi
rc=$?
echo "$rc" > "$2.rc"
exit $rc
