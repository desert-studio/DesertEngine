---
name: desert-engine-debuggers
description: Which instrument answers which defect in DesertEngine and how to run it here - Nsight Graphics frame capture (CLI + MCP), pixel history, GPU trace, hang stacks, crash minidumps, Vulkan validation - with the traps already paid for. Use before briefing a fixer or architect on any visible, hang, crash or speed defect, and whenever a cause is being guessed from frames or code.
---
# Instruments first

A defect is fixed after an instrument named its mechanism, never after a guess from frames. Before any fix brief on a visible, hang, crash or speed defect, run the row below and put the artifact path in the brief.

The brief says `Дефект: <kind>`; the guard accepts only an instrument of that kind (`.claude/tools/limits.py` DEFECT_KINDS). Not every defect needs the GPU debugger:

| Дефект | Symptom | Instrument | Artifact | Not needed when |
|---|---|---|---|---|
| отказ | import/load/asset refusal | the run's log line | editor.log / result.txt | - (a deterministic refusal line is the instrument) |
| логика | camera, pawn, gameplay state | lua probe lines (`PawnProbe.report`, `log(...)` in a `Когда lua` step; `print` is not logged) | editor.log with `[PawnProbe]`/`[Lua]` lines | - |
| пиксель | wrong pixel or colour, missing object in one frame | Nsight capture, pixel history / resource view | `.ngfx-capture` + event id | the log already names a refusal |
| время | flicker, sparkle, shimmer, ghosting, popping | `ngfx-capture -n 2` in the state the owner sees it (camera moving if it is seen moving: a still capture missed it 12-09), then `ngfx.py passdiff CAP FA FB --region X0 Y0 X1 Y1 --out FILE`, or the word `Захват 2 <scene> X0 Y0 X1 Y1` | headed passdiff; `first:` = pass where the change is born | a scenario metric says THAT, never WHERE |
| цена | slow frame, a system over budget | scenario `Мерило` (gpu lines in result.txt) + `profiler_compare`; Nsight GPU trace for one pass; PresentMon for frame pacing | result.txt / `.ngfx-gputrace` / presentmon csv | timings are measured alone on the machine |
| зависание | hang | `python .claude/tools/hang_stacks.py <pid>` (a scenario run, `python scripts/Dev/oasis.py run <TREE> <scn>`, does it itself) | hang-stacks.txt in the run directory | - |
| падение | CPU crash | `Crashes/<id>/crash.txt` + minidump (a scenario run names it in result.txt) | crash.txt / `.dmp` | - |
| валидация | new pass, barrier, layout doubt | scenario word `Валидация` (`DESERT_VULKAN_VALIDATION=1`), result.txt `vuid <n>`; shaders: spirv-val | the run's editor.log | VUIDs are read only from a run with `Валидация` |
| сборка | compile/link error | the build log; one file: `scripts/Dev/compile_check.sh`, clangd | build log | - |

## Nsight Graphics (installed: `C:/Program Files/NVIDIA Corporation/Nsight Graphics 2026.4.1/host/windows-desktop-nomad-x64/`)
Capture from the CLI, in the background (the MCP `ngfx_launch_session` fails after dispatch on this machine):
```
"$NG/ngfx-capture.exe" --no-block-on-interfering-application --no-low-disk-space-check -e '<tree>\build\Bin\Development\Runtime.exe' --wd '<tree>' \
  --capture-countdown-timer 150000 --terminate-after-capture --no-hud --output-dir 'S:\aftmp\ngfx' -o NAME -n 1 \
  --args "--project <tree>\\Projects\\Desert\\Desert.deproj --scene Content/Scenes/<Level>.desce" < /dev/null
```
Traps already paid for:
- `--args` takes ONE string; separate tokens are refused as "arguments not expected".
- Steam (or another overlay) makes it stop and ask: `--no-block-on-interfering-application` and stdin from `/dev/null`.
- Runtime `--travel` without `--travel-shot` exits with code 2 before the first frame: open a level with `--scene`.
- The countdown is milliseconds from launch; it must cover the loading screen (150 s is safe on the barn).
- Look at the capture's screenshot before analysing it: the first barn capture was the default level.

Read a capture with `python .claude/tools/ngfx.py passes|passdiff|call` (stdio ngfx-mcp; the http MCP server `ngfx-workflow` is unreliable here). Nsight path: limits.NSIGHT_HOST.

## Rules
- `Прибор:` = this artifact's path, `Дефект:` its kind; the guard refuses a missing instrument, one of another kind, a headless passdiff; `Причина:` is one file:line or a quoted pass, never a list.
- A later try on a pixel, temporal or cost defect brings an instrument taken after the last red acceptance.
- The instrument runs on the built tree the defect was seen in, by the lead (one GPU program at a time, never beside a build or the editor; guard_shell refuses a second one).
- A fix brief for a visual defect names the pass and the event the instrument found; "TAA looks unstable" is not a cause.
- An instrument that does not work on our frame is a defect of the tooling: fix it first, do not fall back to guessing.
