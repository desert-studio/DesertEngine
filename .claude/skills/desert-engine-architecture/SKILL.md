---
name: desert-engine-architecture
description: DesertEngine architecture rules — layers, ownership, lifetime tiers, data flow, file size, cutting a feature along header contracts. Use when designing or reviewing a change that adds a class, system, render pass, setting, global or event, or touches a file over 2500 lines.
---
# Architecture

Code follows established C++ practice (Core Guidelines, RAII, value semantics, SOLID, GoF; data-oriented on hot paths); UE/AAA are the reference for looks and render techniques, not code organisation. Deviate only where a pattern measurably costs performance, with the number.

`python scripts/Dev/arch_census.py` is a ratchet: `scripts/Dev/arch_baseline.json` may only fall (`land_dev.sh` refuses a rise); `--list RULE` shows the debt, `--update` after a fall. Touching a listed place fixes it whole.

- **Layers**: `Common` → modules → `Desert` → `Editor`/`Runtime`/`Server`; never include or name upward. The renderer reads a frozen frame packet, never the scene. Editor code is unreachable from a packaged game.
- **Ownership**: one owner per value, others ask it — two copies that must agree are a defect even when they agree. Lifetime tiers Engine, Editor, Project, World, LocalPlayer: a subsystem registers in its tier and is passed as a dependency (no new `GetInstance`, mutable static, global current-scene). World data is per world (PIE server and client never see each other). A list of systems, passes or types exists once; entries register themselves.
- **Flow**: change is an event or version, not a per-frame poll; derived data rebuilds when its input key changes, never otherwise. A pass declares RDG reads/writes (a hidden global resource is a defect); a tier dropping work is a scalability group, not an `if`.
- **Size**: a file over 2500 lines may not grow by 100; split by responsibility, never by line number.
- **Parallel packages**: cut along headers; the contract header is written in full first and frozen, carries types and signatures (no shared mutable object), each side compiles against it alone. A C++ pass and its shaders talking through bindings are one package, or the bindings, layouts and dispatch sizes are in the contract.

A design answers: who owns and may write it, when it rebuilds, what a second world/view/player does, what is deleted, which pattern fits, cost in ms and MB per tier, along which header it is cut.
