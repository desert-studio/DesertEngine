# DesertEngine

C++20 / Vulkan game engine: EnTT ECS, RDG renderer, ImGui editor, Lua, its own shader language, JobSystem. Windows and macOS. Answer the owner in Russian; code, commits and comments in English.

## Layout
- `Desert/` — modules (`Common`, `CoreReflection`, `Schema`, `PhysicsCore`, `Audio`, `Net`, `Water`, `Landscape`, `Hair`, `Destruction`, `VFX`, `UI`, `TextCore`, `Render2DCore`) and the engine `Desert/Desert`. Layers: Common → modules → engine → `Editor/`, `Runtime/`, `Server/`.
- `Editor/Resources/Shaders/` — `.shader` programs, `.glslh`. `Projects/` — content. `Scenarios/` — `.scn` acceptance scripts. `scripts/Dev/` — check, land, build, census. `Tools/` — header tool, DesertCtl, migrators.
- Code map: `.claude/CODEMAP.md` (regenerated on every landing); a symbol: `scripts/Dev/sym.sh <Name>`.
- Skills, loaded when the work needs them: `desert-engine-dev` (conventions), `desert-engine-architecture`, `desert-engine-verify` (scenarios, frames, timing), `desert-engine-debuggers` (which instrument names a cause), `desert-engine-look` (judging a picture, goals in `.claude/GOALS.md`).

## Machine (the PC has crashed 9 times — these are refused by hooks)
- One GPU program at a time, and no build beside it (a temporary rule, until the owner replaces the RAM). GPU runs and full builds go through the Oasis queue: `python scripts/Dev/oasis.py run|capture|passdiff|build|wait ...`.
- Compile check of the tree you stand in: `bash scripts/Dev/check.sh` (a tree cut before 2026-12-16 lacks the file: call the main tree's copy by its full path, from inside your tree). It waits for the GPU itself. A worktree without third-party sources is compiled in the shared check tree `<worktrees>/_CHECK` — never edit it and never `rm -rf` it (its third party is links into the main tree). Exit 1 = red, 3 = GPU stayed busy, 4 = the check tree could not be prepared; in both nothing was checked. `--suite <Suite>` builds and runs unit suites.
- Kill by PID, never by image name. Never `sed -i` on a CRLF file. `int/*` branches are local, never pushed.
- Never commit frames, generated projects (`*.vcxproj*`), `Editor/Resources/Assets/`, `ThirdParty/*` extras, autosaves.

## How work flows
Pick the lightest path that fits; the judgment is yours.
- **Small change** (one cause, a few files): do it yourself in a worktree under `S:/wt` — no agents, no design. Subagents cost a context hand-off each way; use them for parallel independent work or a fresh-eyes check, not as a ritual.
- **Feature, look complaint, rework**: `architect` writes one design with packages over disjoint files → one `engineer` per package in parallel, each in its own worktree → `reviewer` (has not seen the author's reasoning) per branch → merge into one local `int/*` tree, one `oasis.py build`, `acceptance` judges the frames → `scripts/Dev/land_dev.sh` lands on `dev`.
- **Proof before the fix**: a defect gets a red scenario step or a failing unit test first, then the change turns it green. Non-visual logic (math, serialization, migration, parsers, containers, net) is proven by a unit suite; what changes the screen — by an opened frame beside its reference. A red check is fixed, never disabled, loosened or skipped.
- **The author verifies its own work**: whoever wrote the code compiles it (`check.sh`), runs its unit suite, and plays its scenario when its tree has a linked Editor (shader-only work in a built tree always can). C++ that changes the screen is seen only after the batch build - the hand-in says exactly what was not run and why, and the lead plays it.
- **Land small and often**: a branch joins `dev` the day it is accepted; unlanded branches and stale worktrees are debt — land or drop them before starting more.
- Model per task is your choice (haiku … fable); the agent files carry defaults.

## Code rules
- No TODO, stub, silent fallback, legacy path beside the new one, new singleton, or content name in a mechanism.
- One source of truth per value; centimetres; serialized data is migrated in the files, in the same branch.
- No exceptions in tasks or destructors; errors are values (`Common::ResultStr`).
- No new dependency or fourth config file without the owner's yes.

`.claude/archive/` holds the retired process documents — history, not instructions.
