---
name: desert-engine-debuggers
description: Which instrument answers which defect in DesertEngine and how to run it here - Nsight Graphics frame capture (CLI + MCP), pixel history, GPU trace, Aftermath, hang stacks, crash minidumps, Vulkan validation - with the traps already paid for. Use before briefing a fixer or architect on any visible, hang, crash or speed defect, and whenever a cause is being guessed from frames or code.
---
# Instruments first

A defect is fixed after an instrument named its mechanism, never after a guess from frames. Before any fix brief on a visible, hang, crash or speed defect, run the row below and put the artifact path in the brief.

| Symptom | Instrument | Artifact |
|---|---|---|
| wrong pixel, wrong colour, missing object | Nsight frame capture, pixel history / resource view | `.ngfx-capture` + event id |
| flicker, sparkle, shimmer | Nsight capture of N consecutive frames (`-n N`) while the camera moves; first pass where adjacent frames diverge | captures + pass name |
| slow frame | Nsight GPU trace (`ngfx_take_gpu_trace`) or the engine's own GPU timings | trace + the pass and its ms |
| hang | `python .claude/tools/hang_stacks.py <pid>` | stacks of every thread |
| CPU crash | the minidump written by `Common/Core/CrashHandler.cpp` | `.dmp` + faulting stack |
| VK_ERROR_DEVICE_LOST | Nsight Aftermath dump (`ngfx_open_aftermath_dump`) | `.nv-gpudmp` |
| new pass, barrier, layout doubt | `DESERT_VULKAN_VALIDATION=1` (Khronos layer, sync validation) | the log lines |

## Nsight Graphics (installed: `C:/Program Files/NVIDIA Corporation/Nsight Graphics 2026.4.1/host/windows-desktop-nomad-x64/`)
Capture from the CLI, in the background (the MCP `ngfx_launch_session` fails after dispatch on this machine):
```
"$NG/ngfx-capture.exe" --no-block-on-interfering-application -e '<tree>\build\Bin\Development\Runtime.exe' --wd '<tree>' \
  --capture-countdown-timer 150000 --terminate-after-capture --no-hud --output-dir 'S:\aftmp\ngfx' -o NAME -n 1 \
  --args "--project <tree>\\Projects\\Desert\\Desert.deproj --scene Content/Scenes/<Level>.desce" < /dev/null
```
Traps already paid for:
- `--args` takes ONE string; separate tokens are refused as "arguments not expected".
- Steam (or another overlay) makes it stop and ask: `--no-block-on-interfering-application` and stdin from `/dev/null`.
- Runtime `--travel` without `--travel-shot` exits with code 2 before the first frame: open a level with `--scene`.
- The countdown is milliseconds from launch; it must cover the loading screen (150 s is safe on the barn).
- Look at the capture's screenshot before analysing it: the first barn capture was the default level.

Read it through MCP server `ngfx-workflow` (http 127.0.0.1:7661; after a reboot start it hidden: `ngfx-mcp.exe --transport http --port 7661 --allow-unauthenticated --log-level warning`): `ngfx_open_artifact` the file, then `ngfx_query` entities `markers`, `draws`, `dispatches`, `resources`, `bindings`, `shader_sources`. The engine's debug regions are the marker tree. Docs: `docs/ngfx-mcp/*.md` beside the binaries. A capture is ~2 GB: keep it in `S:/aftmp/ngfx`, never in a tree.

## RenderDoc 1.47
`.claude/tools/rdoc.py capture|passes|pixel|save` drives qrenderdoc's embedded Python (a window flashes). It has not yet produced a capture of Runtime here; prove it with `--scene` before relying on it, otherwise use Nsight.

## Rules
- The brief's `Прибор:` is this artifact's path; agent_guard refuses a fixer or architect on a defect without an existing one, and a fixer without `Причина:`.
- A scenario that hangs is dumped by `play_scenario.py` itself: `hang-stacks.txt` and `editor-hang.dmp` in the run directory (Windows).
- The instrument runs on the built tree the defect was seen in, by the lead (one GPU program at a time, never beside a build or the editor).
- A fix brief for a visual defect names the pass and the event the instrument found; "TAA looks unstable" is not a cause.
- An instrument that does not work on our frame is a defect of the tooling: fix it first, do not fall back to guessing.
