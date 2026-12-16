---
name: desert-engine-look
description: How a visible DesertEngine feature (water, foliage, sky, light, materials, shadows, characters) is judged against a reference and closed, and the blind polish loop (gauntlet.py). Use when something looks wrong or is not liked, when designing or accepting anything visible, and before saying a picture is better.
---
# Look

Goals with numbers: `.claude/GOALS.md` (section: Замысел, Видно — rows with number and threshold, Сцена — still + moving + hard cut, Эталон, Физика, Скорость, Этапы, Не входит). «лучше», «nextgen» are not goals until they are a row with a number. Judged against:
- Light — our converged path tracer, same scene and camera, by a number.
- Stability — the deterministic frame (`Мерило`); flicker = neighbour-frame difference above that floor.
- Behaviour — physical laws, numbers in the scenario.
- Look — 0/1/2 checklist vs real video of the same composition; clips of the 2–3 best games are the bar, never the template.
- Speed — a system's ms never rise build to build, no worse than the best known technique at equal quality.

## Closing a complaint
1. Reference first: real video/photo, same composition. UE and AAA techniques inform the design; they are not the reference.
2. Real path: game view of a real scene (Bistro, water scenes), day and night, near and far, moving and still; never a probe scene alone.
3. List every difference (silhouette, density, albedo, normals, roughness, transmission, shadow contact, AO, GI, reflections, fog, LOD pop, ghosting, aliasing, tone); group by cause. The complaint is the scope: one design over everything that makes it bad.
4. Prove each cause: view mode, channel off, PT vs raster (agree = content/material, disagree = raster lighting), a number in linear HDR. Content causes are fixed in content, not with a shader constant.
5. Accept side by side: reference | before | after, same camera, exposure, time; every row closed or named open.

## Polish loop
When every named difference is closed and the frame still loses: `python .claude/skills/desert-engine-look/scripts/gauntlet.py init --slug X`, then `next` prints each round's steps (ledger in `.gauntlet/<slug>/`). Blind pairs (never open `key.json`), verdict written before `reveal`, ONE change per round, the rest to `open_gaps.md`; lenses only tighten and coherence judges every frame. Git holds the ledger, never frames.

Anti-aliasing: DLSS judged by eye is the reference (owner 12-16); TSR, FSR, TAA and None are compared to the DLSS frame of the same view, never by frame-difference flicker numbers.
