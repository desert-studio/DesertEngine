---
name: desert-engine-spec
description: How a feature the owner assigns is specified whole before any design or code in DesertEngine — what is visible, scene and camera path, reference, numbers with thresholds, a valid measure, stages and what is out of scope — asked back from the owner until nothing is left to guess. Use whenever the owner assigns a feature or a look complaint, when a task has no number, before launching an architect, and on Mac and Windows alike.
---
# Spec

The owner approves the end result before work starts (12-01). A spec is done when two people reading it would build and judge the same thing. The approved goals live in `.claude/GOALS.md`; a new feature adds its section there.

## The «ideal» rule (owner-approved 12-01, the same for every visible feature)
- **Light** = our converged path tracer (≥ 4096 spp), same scene and camera; the fast frame is compared by a number.
- **Stability** = the deterministic frame (all stochastic terms frozen); flicker = neighbour-frame difference above that floor.
- **Behaviour** = physical laws, the numbers in the scenario.
- **Look** = a checklist scored 0/1/2 against real video of the same composition, with clips of the 2–3 best games beside it as the bar, never as a template; a judge agent scores blind; pass = every row not worse than the best game and closer to the real video.
- **Speed** = no target GPU; a system's ms never rise build to build and are not worse than the best known technique at equal quality; measured on one reference machine only so numbers compare. Budgets live in quality presets the user creates (assets); shipped presets are examples.
- **Final** = the owner's yes on a fly-through video.

## Steps
1. **Read what is missing.** Against the template below, list each field the owner's words do not fix.
2. **Ask back, once, in one batch.** `AskUserQuestion`, ≤ 4 questions, each standalone, each with 2–4 concrete options and your recommendation first. Ask only what is the owner's to decide (what they want to see, scope, priority); decide technique and numbers yourself and show them for a yes.
3. **Propose the numbers.** Every row gets a number and a threshold; an unknown threshold is written «by measurement before code» with the measure named.
4. **Prove the measure.** Two runs with no change must differ by less than a third of the threshold. Otherwise the first stage is fixing the measure; no feature code before it.
5. **Write the section** into `.claude/GOALS.md` and get the owner's «да». Then the architect brief carries `Цель:`, `Сцена:` (a `.scn`), `Число:`, `Не входит:` (agent_guard refuses an architect without them).

## Template
```
## <Feature>
Замысел: one paragraph in the owner's words — what a player sees and does.
Видно: the checklist rows (each scored 0/1/2), each with its number and threshold.
Сцена: .scn path, camera path (still + moving + hard cut), day/night if it matters.
Эталон: real video/photo of the same composition; game clips as the bar.
Физика: the laws and their numbers (if it moves).
Скорость: which preset, the ms rule above.
Этапы: X0..Xn, each lands in dev before the next; X0 is the measure when it is not yet valid.
Не входит: what is explicitly out, and where it goes instead.
Стоп: 2 failed tries on one stage → stop and report to the owner.
```

## Traps
- A word like «лучше», «как в жизни», «идеально», «nextgen» is not a goal until it is a checklist row with a number.
- A green report over a broken frame (water spikes 12-01) means the measure missed the defect: add the row that catches it before fixing.
- Scope grows only at the end of the stage list, never mid-stage.
