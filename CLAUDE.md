# DesertEngine

C++20 / Vulkan game engine: EnTT ECS, RDG renderer, ImGui editor, Lua, its own shader language, JobSystem. Windows and macOS. Answer the owner in Russian; code, commits and comments in English.

## Layout
- `Desert/` — modules (`Common`, `CoreReflection`, `Schema`, `PhysicsCore`, `Audio`, `Net`, `Water`, `Landscape`, `Hair`, `Destruction`, `VFX`, `UI`, `TextCore`, `Render2DCore`) and the engine `Desert/Desert`. Layers: Common → modules → engine → `Editor/`, `Runtime/`, `Server/`.
- `Editor/Resources/Shaders/` — `.shader` programs, `.glslh`. `Projects/` — content. `Scenarios/` — `.scn` acceptance scripts. `scripts/Dev/` — land, build, census. `Tools/` — header tool, DesertCtl, migrators.

## Where each rule lives (one place each)
- Numbers and paths of the process (agents, calls, brief and report sizes, builds, board batches): `.claude/tools/limits.py` — documents name the constant, never the value.
- The lead's procedure (goals in `.claude/GOALS.md`, instrument before a defect brief, a feature in a day, refusal, polish): skill `desert-engine-lead`; state: `python .claude/tools/studio.py digest`.
- Architecture (code reference = C++ patterns): skill `desert-engine-architecture`; `python scripts/Dev/arch_census.py` may only fall.
- Visible things (reference = real video, games as the bar): skill `desert-engine-look`. Conventions, settings, migration: `desert-engine-dev`. Done means: the agent files `engineer.md`, `reviewer.md`. Proof: `desert-engine-verify`; instruments first: `desert-engine-debuggers`.
- Roles, build, board, branches, the lead's context: `.claude/LEAD_PROTOCOL.md`, by topic; dated traps: `.claude/LESSONS.md`.
- The wrapper checks itself (budgets, stale facts, duplicates): `python .claude/tools/wrapper_lint.py`.
- What the hooks refuse: `.claude/tools/agent_guard.py` (listed by its self-check at session start).

## Build and run
- One build per batch, by the lead, through `.claude/tools/build_land.sh` (build_gate refuses every other entry); never while the editor runs. Agents never build.
- Landing: `.claude/tools/land_batch.py` (build, acceptance `passed`, `scripts/Dev/land_dev.sh`); trunk is `dev`, a branch lives a day, `int/*` stays local.
- Editor: only through a scenario (`python scripts/Dev/oasis.py run <tree> <scn>`; `play_scenario.py` is its internal player), one at a time. Writing and running tests is off until the owner re-enables it; test projects still compile.

## Hard rules
- No TODO, stub, silent fallback, legacy path, new singleton or content name in a mechanism.
- One source of truth per value; centimetres; migrate serialized data in the files, at once.
- No exceptions in tasks or destructors; errors are values.
- Never commit frames, generated projects (`*.vcxproj*`), `Editor/Resources/Assets/`, `ThirdParty/*` extras, autosaves.
- Never kill a process by image name. Never `sed -i` on a CRLF file.
- Notion: writes `python .claude/tools/studio.py board`, reads `.claude/tools/notion_board.py card|find|queue|counts|sync` (token `~/.claude/notion_token`); only the Wiki through `Agent(subagent_type: "board")`. Tasks and designs live there, not in `Docs/`.
