---
name: desert-engine-verify
description: How a change is proven in DesertEngine — .scn scenarios and frames, when a frame can be believed, numeric comparison and noise floor, temporal defects, knock-out hunts, timing on a shared machine. Use when writing a scenario, accepting a build, comparing frames, hunting a visual defect's cause, or reporting a timing.
---
# Proof

A tonemapper reduced to identity, radiance 5000× too large, a cloud shadow marching the far side of the planet, an empty sky at 50 % coverage: all shipped built and reviewed, each a minute's work for anyone who opened a frame. What changes the screen is proven by an opened frame beside the reference. What does not (math, serialization, migration, parsers, containers, net) is proven by a unit suite: `bash scripts/Dev/check.sh --suite <Suite>` builds and runs it (one line per suite, failed names printed). Either proof is written red first and never loosened to pass.

## Scenario
`Scenarios/<Subsystem>/<CODE>.scn`, committed with the code; `#` comments, first one is the title.
```
# WATER-FALLS: a fall has foam at its foot and mist above it
Проект     Projects/Desert/Desert.deproj --scene Content/Scenes/Falls.desce
Дано       <DesertCtl args>               setup
Когда      <DesertCtl args>               action under test; `Когда lua "…"` runs Lua
Когда-файл touch <path>                   outside edit (hot reload)
Мерило                                    frozen noise; .pfm per Тогда-вид; gpu ms per system in result.txt
Тогда      fall_ui   the Water panel shows the foam row      whole window
Тогда-вид  fall_foot white foam at the foot, none on the pool    viewport only
Порог      fall_foot mean > 0.18
```
- Run: `python scripts/Dev/oasis.py run <TREE> <scn> [--view MODE]`, then `oasis.py wait ID`. No sleeps: a DesertCtl reply means the step finished and its frame was presented; the first refused step stops the run with `fail.png`. Output `<scratch>/<CODE>/frames/scn-latest/`: frames, `index.txt`, `result.txt` (PASS/FAIL first), `editor.log`.
- `Порог` metrics: docstring of `scripts/Dev/frames_metric.py` (mean, max, ref:, flicker*, shift*, hdr-*, posepop, profile:). Set thresholds after two unchanged runs: valid when they differ by under a third of the threshold.
- `Тогда` (window) and `Тогда-вид` (viewport) never substitute. Two frames per change: what it fixed, what it could break. Temporal work (TAA, reprojection, accumulation, streaming) needs frames after camera motion — a fixed camera reprojects exactly.
- Traps: `--shot-frames` < 5 → black PNG; minimised editor → no shots; `--shot` needs a visible window, `--camera` needs `--shot`; a view mode persists across launches; Bistro comes from the project repo (an old copy gave an empty scene, rc=0); check which editor binary ran (a stale Debug one was picked once). macOS: `scripts/MacOS/RunEditor.sh` only (the player does it).

## Believing a frame
1. `editor.log` first: VUID, `did not execute`, `refused`. Zero VUIDs + black frame = nothing drawn.
2. Open it. Black/blank is FAIL (two blanks compare equal).
3. Numbers before any claim: `scripts/Dev/frames_compare.py a b diff` (share, max, mean, bbox); `frames_triage.py RUN [REF]` picks frames to open. A thumbnail "blurred shadow" was 0.013/255.
4. Noise floor is per scene: two runs, same build, first. Wall-clock effects lift it. A zero floor locates a change; it never says better.
5. Discard the first render in a fresh worktree and after a shader edit (cook-cache miss; 100 % of pixels differed once).
6. Two trees compare only with the same `Editor/imgui.ini` and default machine settings (`machine.json` faked a 3458-pixel regression); check trace resolution in both logs. A GI/RT method in machine settings is a ceiling: read the method the log reports.

Not proof: it builds, review passed, clean log, a number moved, an unopened frame or one without reference, a thumbnail grid, a diff without a floor, one flattering angle.

## Finding the mechanism
Instrument first (`desert-engine-debuggers`), then: render the suspect quantity as colour or use a view mode; knock out one contributor at a time and publish the table — better, a dose: one knob at 5–6 values in one run names cause and size without a build (FSR VelocityFactor 1000..0 → 1.82..0.41); drop a hypothesis the dose does not move. Resolution change: screen-locked vs world-locked. State the mechanism with numbers ("stride 700 m where the structure is 391 m"); a script reproducing a logged quantity exactly makes the design arithmetic. Build ground truth when possible (converged PT). Record disproved hypotheses.

Most defects were two correct values that disagreed (fade end vs view distance, C++ mirror vs shader): state the agreement in code. Bounds ("a step cannot scatter more light than its source") and monotonicity ("more cloud above a low sample than a high one") catch whole classes.

Temporal (flicker, smear, pop; GRASS-AA 12-10): truth is the same pose converged (`Когда frames 48 --series held --warmup 30 --hold 32`), compared by index (`posepop`) — absolute flicker has a floor equal to sharpness. One scenario holds every AA method on the same poses, a threshold each; land only when all hold (caught exposure: DLSS posepop 1 → 36). Fix the resolve's input (SDK default, mip bias, exposure), not the resolve. A new red threshold: diff its settings against a passing scenario first (missing Resolution 100 %: TSR 37.9 vs 50.3). An "SDK contract" change with no measured gain does not land.

## Timing
- PC unlocked, display on (locked: GPU P8, 1.5–7× slow; display off: ~4 FPS, ~200 ms Unaccounted); VRAM budget line under budget (over: WDDM paging, 10–100× slow).
- Interleave A/B in one session, minimum of N with spread, never the mean; 20 minutes apart is not comparable. Shader-only A/B: swap the file (cooked at run time), discard the first run.
- Report configuration (`scripts/Dev/dev_config.txt`), resolution, scene, floor.
- A measured refusal is a finished task: numbers with floor, what it stands on (task nature / our content with a return condition / expired premise), recorded in the commit or at the site. Never: ship what never fires, a knob hiding a defect, a budget raised until one angle looks fine.
