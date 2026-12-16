---
name: desert-engine-dev
description: DesertEngine code conventions — errors as values, serialization, codegen, migration, settings files, ECS systems, RenderCommandBuffer, Vulkan lifetimes, reversed-Z, shader language and cache, JobSystem, optimisation, footguns. Use when writing or reviewing engine, editor or shader code.
---
# Conventions

Use what exists. Structure: skill `desert-engine-architecture`. Map: `.claude/CODEMAP.md`; a symbol: `scripts/Dev/sym.sh <Name>`. A one-line fix is a one-line change; a new subsystem, serialized format or render pass gets a design first.

## Core
- Errors: `Common::ResultStr<T>` / `BoolResultStr`; `Common::MakeError<T>("…")`, `MakeSuccess(v)`, caller checks `IsSuccess()` (`Common/Core/ResultStr.hpp`).
- Serialization: `rfl::json`, plain aggregates. Codegen: `Tools/DesertHeaderTool` → `Engine/Generated/`; never hand-edit, change the annotation.
- No generated-language walls in C++: shader boilerplate is shared `.glslh` configured by `#define`s (`Common/GraphVertex.glslh`, `TimeUB.glslh`); a generator emits structure and unique expressions only.
- Centimetres: sweep an old subsystem you touch for metres (a draw distance of 45 was 45 cm); comment dimensionless ratios.
- Hot-path memory: stack → arena → pool → frame allocator → heap; reuse scratch across frames.

## Migration
The replacing change deletes the old path (field, serialization, UI, shader); no deprecated read, flag, `#ifdef`, double write. A file has a version; the migration N→N+1 is pure (old property tree in, new out), names both versions, logs file, versions and fields moved. `Projects/*/Content/` is converted in the same branch with `scripts/Dev/migrate.sh`; rollback is `git revert`.

## Where a setting goes
`~/.desertengine/editor.json` (one person's editor; Runtime never reads it), `<Name>.deproj` (the product), `<Name>.desce` (the level). Describes the file itself → its metadata; two people want different values at once → `editor.json`; per level → `.desce`; else `.deproj`. Quality knob: at its cheapest value is the level rendered worse (machine quality) or mis-authored (level data)? A fourth config file is the owner's call.

## ECS
System = `Desert::ECS::System::Update(entt::registry&, Graphic::Render::RenderCommandBuffer&, const Common::Timestep&)`. `CanRunParallel()` is `true` only when read-only (no structural change, no write another same-frame system reads); parallel systems get their own command buffers, executed in registration order. Lua, input, physics, consumed components → `false`; a wrong `true` is a data race. Iterate `registry.view<…>()`, no per-entity virtuals.

## Rendering and Vulkan
- Record into a `RenderCommandBuffer`, never issue immediately. Editor-only visuals go through the Editor Pass API as real passes.
- Data-driven materials (`MaterialComponent.ShaderName`) get engine data via opt-in uniform blocks found by reflection name (`TimeUB`, `DirectionLightsUB`); new engine data = new named block filled in `MeshRenderer`.
- Post, IBL, exposure are compute; prefer compute and shared LUTs to per-fragment recomputation.
- Pipeline layouts, push-constant ranges, descriptor set layouts outlive their pipelines in a stable owner, never a temporary (dangling `VkPushConstantRange` cost FPS, `868b6b2`).
- Reversed-Z, `DEPTH32F`: projections from `Core/Projection.hpp`, clear 0, compare `Greater`. `.shader` `ZTest Less` still means nearer wins; the mapping lives once in `PipelineCache`, never mirrored in a `.shader`. Shadow cascades keep standard Z (ortho) with a raw compare op.
- Spec constants: `ComputePipeline` spec takes an int32 vector. Vulkan silently ignores an undeclared id: check it in the SPIR-V, or get a correct, slow frame.
- Compute: `texture()` is undefined (no derivatives); use `textureLod(…, 0.0f)`.

## Shaders
Desert Shader Language: `Shader "Name" { Domain … Properties … State … Vertex{} Fragment{} Pass "Depth"{} }`; only `Surface`/`Terrain` are material-assignable (`ShaderProgramMeta::IsUserAssignable`). SPIR-V cached in `Cooked/ShaderCache` by hash of the resolved source — every include/define must be in the hash or stale SPIR-V is served (the model for any expensive cook). Shader Graph compiles a node `Document` to `.shader`; one catalogue `Specs()` drives palette and compiler.

## Concurrency
`Common::JobSystem` only, passed as a dependency: `Submit`, `Async` (future), `ParallelFor` (blocks, caller works). No `std::thread`/`std::async`. Task bodies `noexcept`, errors as values, `Join` never throws. Jobs never touch GPU, AssetManager or registry: gather on workers, mutate on the owning thread.

## Optimisation
Profile first (Optick `OPTICK_EVENT`, viewport Perf HUD). Then: no per-frame allocation; cache by content hash; parallelise independent read-only CPU work keeping draw order; batch GPU work, no per-draw pipeline/layout churn or redundant descriptor updates. Re-measure in the `scripts/Dev/dev_config.txt` configuration (method: `desert-engine-verify`).

## Footguns
- A mechanism naming content — check first in review.
- A C++/GLSL mirror with one reader: the second copy is the defect.
- A default hiding a missing serialized field is a silent fallback.
- Two numbers that must agree, silently: derive the default from the relation, let presets choose within a stated range, warn with the number the scene should have (`CloudWeatherScale`, `CloudMarchScale`, `CloudLayerAspect`). Warn about physics, not taste.
