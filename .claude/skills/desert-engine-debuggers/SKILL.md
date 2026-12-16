---
name: desert-engine-debuggers
description: Which instrument names the mechanism of which DesertEngine defect and how to run it here — Nsight capture and passdiff, pixel history, GPU trace, hang stacks, crash dumps, Vulkan validation, Lua probes — with paid-for traps. Use before fixing or designing against any visible, hang, crash or speed defect, and whenever a cause is being guessed.
---
# Instruments first

Fix after an instrument named the mechanism (pass, event, `file:line`, resource, thread), never after a guess from frames: a frame metric says THAT, the instrument says WHERE. Run it on the built tree that shows the defect, through `scripts/Dev/oasis.py` (one GPU program at a time).

| Defect | Instrument → artifact |
|---|---|
| refusal (import, load, asset) | the log line → editor.log / result.txt |
| logic (camera, pawn, gameplay) | `PawnProbe.report`, `log(...)` in a `Когда lua "…"` step (`print` is not logged) → `[PawnProbe]`/`[Lua]` lines |
| pixel (wrong colour, missing object) | Nsight capture: pixel history, resource view → `.ngfx-capture` + event id |
| temporal (flicker, sparkle, ghosting, pop) | capture ≥2 frames in the state the owner sees (camera moving if seen moving: a still capture was bit-identical), passdiff → `first:` = the pass where the change is born |
| cost | scenario `Мерило` (`gpu <System> <ms>`) + `scripts/Dev/profiler_compare.py`; Nsight GPU trace per pass; PresentMon for pacing |
| hang | `python .claude/tools/hang_stacks.py <pid>` (a scenario does it itself past a deadline) → hang-stacks.txt, editor-hang.dmp |
| crash | `Crashes/<id>/crash.txt` + minidump, named in result.txt |
| validation (pass, barrier, layout) | scenario word `Валидация` (`DESERT_VULKAN_VALIDATION=1`, `vuid <n>` in result.txt); spirv-val for shaders. Read VUIDs only from such a run |
| build | `bash scripts/Dev/check.sh` from inside the tree (objects of the branch, first errors, no link); the batch build log; clangd |

## Nsight Graphics
- Capture: `oasis.py capture TREE SCN FRAMES SCENE X0 Y0 X1 Y1`, or scenario word `Захват N <scene.desce> X0 Y0 X1 Y1` (after the editor closes, the tree's Runtime plays the scene under ngfx-capture, then `passdiff-capture.txt` of the first two frames). A raw `ngfx-capture` call is refused.
- Read: `oasis.py passdiff CAP FA FB X0 Y0 X1 Y1 --out FILE [--grep T]` (the queue runs `.claude/tools/ngfx.py` over stdio ngfx-mcp; calling that file directly is refused); GUI: `oasis.py open CAP`. The http MCP `ngfx-workflow` is unreliable; MCP `ngfx_launch_session` fails after dispatch here. Path: `limits.NSIGHT_HOST`.
- Look at the capture's screenshot first (the first barn capture was the default level).
- `capture_run` in `.claude/tools/play_scenario.py` holds the paid-for ngfx-capture flags (one-string `--args`; overlay block → `--no-block-on-interfering-application` + stdin `/dev/null`; `--scene`, since `--travel` without `--travel-shot` exits 2; countdown covers loading, 150 s on the barn) — keep them when editing it.

A visual fix names the pass and event found ("TAA looks unstable" is not a cause). Knock-out comes second (`desert-engine-verify`). An instrument that fails on our frame is a tooling defect: fix it, don't guess.
