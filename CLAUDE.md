# DesertEngine

C++20 / Vulkan game engine: EnTT ECS, RDG renderer, ImGui editor, Lua, its own shader language, JobSystem. Windows and macOS. Answer the owner in Russian; code, commits and comments in English.

## Layout
- `Desert/` — modules (`Common`, `CoreReflection`, `Schema`, `PhysicsCore`, `Audio`, `Net`, `Water`, `Landscape`, `Hair`, `Destruction`, `VFX`, `UI`, `TextCore`, `Render2DCore`) and the engine `Desert/Desert`. Layers: Common → modules → engine → `Editor/`, `Runtime/`, `Server/`.
- `Editor/Resources/Shaders/` — `.shader` programs, `.glslh`. `Projects/` — content. `Scenarios/` — `.scn` acceptance scripts. `scripts/Dev/` — land, build, census. `Tools/` — header tool, DesertCtl, migrators.
- Code map: `.claude/CODEMAP.md` (regenerated on every landing by `land_dev.sh`) — read it before searching the tree.
- Skills: `desert-engine-dev` (conventions), `desert-engine-architecture`, `desert-engine-verify` (scenarios, frames), `desert-engine-debuggers` (Nsight), `desert-engine-look`.

## Build and run
- Everything that holds the GPU or builds goes through Oasis: `python scripts/Dev/oasis.py run|capture|passdiff|build|wait ...`. One GPU program at a time; a build never beside one (the PC has crashed 9 times).
- Agents code in their own worktree and push; the lead merges into a local `int/*` branch and builds once. Landing: `scripts/Dev/land_dev.sh`; trunk is `dev`; `int/*` is never pushed.

## Hard rules (enforced by `.claude/tools/safety_guard.py`)
- No TODO, stub, silent fallback, legacy path, new singleton or content name in a mechanism.
- One source of truth per value; centimetres; migrate serialized data in the files, at once.
- No exceptions in tasks or destructors; errors are values.
- Never commit frames, generated projects (`*.vcxproj*`), `Editor/Resources/Assets/`, `ThirdParty/*` extras, autosaves.
- Never kill a process by image name. Never `sed -i` on a CRLF file.

Old process documents (lead protocol, lessons, pains) are in `.claude/archive/` for reference only.
