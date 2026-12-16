---
name: desert-engine-lead
description: The lead's procedure in DesertEngine, from the owner's words to a landing the same day — the goal with numbers (GOALS.md), the instrument before any defect brief, one design cut into parallel packages, the author's own review, one batch build and acceptance through land_batch.py, the measured refusal, and the blind-judged polish loop (scripts/gauntlet.py). Use whenever the owner assigns a feature or a complaint, before launching an architect or a fixer, when `studio.py digest` says so, and before a second try on one scenario.
---
# The lead's procedure

Numbers are `limits.*` (`python .claude/tools/limits.py`); state is `python .claude/tools/studio.py digest`; refusals are the hooks'. Roles, build, board, branches and context: `.claude/LEAD_PROTOCOL.md`. The unit of work is the feature, never the pass: measured 11-25, 106 features took three passes or more, median five.

## 0. Between tasks — initiative (owner 12-16)
The lead does not wait for the owner's words. Every wait (build, scenario, agent) goes to the top open item of `.claude/PAINS.md` (`studio.py digest` prints it). The owner's «почему ты не…», «опять», «сам», a second extra pass of your own, a wrapper refusal on a formality: one line in PAINS in the same turn (quote → next action). A pain seen twice is closed only by a mechanism (a hook, a script, a scenario), never by a promise. Tooling, measurement and audits need no «да»; the owner's «пауза» stops everything.

## 1. Цель — numbers before design (owner 12-01)
A goal is done when two people reading it would build and judge the same thing. The approved goals are `.claude/GOALS.md`; a new feature adds its section; the owner hears «понял так» and the lead launches. An abstract task: write the section yourself, tell the owner one line «понял так», launch. Ask (`AskUserQuestion`, one batch, at most four questions, options with your recommendation first) only what the player sees and cannot be derived; technique and numbers are yours.
- **Light** = our converged path tracer, same scene and camera; the fast frame is compared by a number.
- **Stability** = the deterministic frame (stochastic terms frozen); flicker = neighbour-frame difference above that floor.
- **Behaviour** = physical laws, the numbers in the scenario.
- **Look** = a 0/1/2 checklist against REAL VIDEO of the same composition; clips of the 2–3 best games beside it are the bar, never the template; a judge agent scores blind.
- **Speed** = a system's ms never rise build to build and are not worse than the best known technique at equal quality, on one reference machine.
- **Final** = the owner's yes on a fly-through video.
- A measure is valid when two runs with no change differ by less than a third of the threshold; otherwise stage X0 fixes the measure, and no feature code comes before it. «лучше», «как в жизни», «nextgen» are not goals until they are a row with a number.

Section template in GOALS.md: `Замысел`, `Видно` (rows, number, threshold), `Сцена` (.scn, still + moving + hard cut), `Эталон`, `Физика`, `Скорость`, `Этапы` X0..Xn (each lands before the next), `Не входит`, `Стоп` (two failed tries on a stage → report to the owner).

## 2. Прибор — the instrument before the first brief on a defect
A defect (visible, hang, crash, speed) gets its instrument run BEFORE the architect or fixer: the row of skill `desert-engine-debuggers`, by the lead on the built tree. The brief carries `Прибор: <existing artifact path>` (a capture, stacks, a dump, a trace, a log — never a frame, a `.scn` or a brief) and a fixer brief also `Причина:` naming the mechanism (`file:line`, pass, resource, thread, lock). A new feature carries `Фича: <GOALS.md heading>` instead. agent_guard refuses the launch without them; `studio.py plan` refuses a design without either; a landing fix («ПОСАДКА:») is exempt. Knock-out is the second step, once the instrument named a suspect.

## 3. A feature in one day
| Stage | Who | Command | Who refuses |
|---|---|---|---|
| design | `architect` (model named by the lead) | prompt with `<CODE>-DESIGN.md`, `Цель:`/`Сцена:`/`Число:`/`Не входит:`, `Прибор:` or `Фича:` | `pipeline.design_errors` at hand-in |
| plan | lead | `studio.py plan CODE DESIGN.md` | Прибор/Фича, features in flight, unlanded baseline |
| code | `engineer` × packages, one response | the lines `plan` prints (`studio.py launch CODE` again) | agent_guard: planned package, file ownership |
| review | the package's OWN author calls `reviewer` («## Цепочка»), fixes RETURN in the same run | `studio.py accept CODE-A` | lead never launches a reviewer; accept checks the branch (no TODO/stub/thread/singleton, census, ThirdParty) |
| build + accept | lead, every feature of the batch | `python .claude/tools/land_batch.py start LOG CODE…` (background) → its one `Agent(acceptance)` line | build_gate; acceptance records `studio.py passed|failed CODE` |
| land | lead, the same day | `python .claude/tools/land_batch.py finish CODE…` | nothing lands without `passed` |

A feature too big for one run is cut by INTERFACE into at most `limits.MAX_PACKAGES` packages, never spread over days:
1. `### Контракт` — the shared headers, written in full beside the design (`<design>-contract/…`); packages know each other only through them.
2. `### Пакет A..D` — `Файлы:` (file, `Dir/`, glob; disjoint sets) and `Закрывает:` (ids of `## Отличия`, each in exactly one package).
3. An engineer edits only its files, reports `CONTRACT-BREAK:` / `NEEDS:` instead of reaching over, pushes `task/CODE-A`.
4. `CONTRACT-BREAK` → the architect changes the contract once, affected packages get one run. Bigger than the package cap: two features, two designs, one contract, the same day.
- The owner's complaint is the scope: "water looks bad" is one design over everything that makes it bad.
- Red scenario before code (`Порог` + `Красный:`, `pipeline.red_errors`); a proven cause before a retry (`Замер:` + new `Причина:`, `pipeline.topic_refusal`); done = the scenario green on the batch build.
- Owner 11-27: a package whose scenario passes and whose review names only cases outside it merges after the FIRST review; the rest becomes a card.
- One defect (`limits.FIX_BRIEF` items) skips design: `fixer` with `## Архитектура`, `## Сценарий`, `## Сделать`, `## Цепочка`, `Прибор:`, `Причина:`. First `python .claude/tools/not_in_dev.py` — the fix may sit in an unlanded branch.
- A heavy look/render task (two tries or an unmeasured cause) goes WHOLE to Fable; a measured `file:line` goes to Opus. A defect surviving two landed fixes gets a `Корень:` hunt over the whole path (`pipeline.root_refusal`), not the next remainder.
- At most `limits.FEATURES_IN_FLIGHT` features between plan and landed; one older than `limits.FEATURE_MAX_AGE_H` stops new plans until it lands or `studio.py drop CODE "why"`.

## 4. A measured refusal counts as done
When the work does not earn its cost, the deliverable is the measurement and the refusal:
- numbers, not impressions: what was measured, on what, and the noise floor;
- what it stands on: the nature of the task (does not age), our own content (carries a return condition), or a premise that has since expired (void);
- recorded where it will be found: the commit, the card, a comment at the site; a disproved hypothesis gets the same;
- a reviewed refusal is justified again in writing or becomes a task; on a return, change the input first, measure second.
Still forbidden: shipping something that never fires, a knob that hides a defect, a budget raised until one angle looks fine. `studio.py accept CODE refused` closes the run.

## 5. Polish — one artifact, one standard, many blind rounds
Building is fan-out (section 3); polishing is a loop. A look complaint whose causes are known is a feature; the loop is for what remains when every named difference is closed and the frame still loses. The entry is counted: after `limits.TOPIC_TRIES` tries on one scenario `pipeline.topic_refusal` wants this loop's `BAR.md` in the brief.
- The bar is openable and subject-matched; `BAR.md` says what it can and cannot decide (reference: skill `desert-engine-look`).
- Ledger in `.gauntlet/<slug>/`, made by `python .claude/skills/desert-engine-lead/scripts/gauntlet.py init|next|pair|reveal|log|audit` — never hand-written.
- A round: gates (`scripts/Dev/arch_census.py`, code in a built batch) → capture by the scenario → `pair --ours --ref` (blind; never open `key.json`) → `rounds/NN/verdict.md` before `reveal` (sha256 recorded, `audit` re-checks) → ONE change; the rest goes to `open_gaps.md` → `log`.
- `--outcome refused` closes a round by section 4. The lens rotates through `RUBRIC.md` (silhouette, light, scale, coherence); lenses are only tightened; coherence judges every frame of the scenario, not the flattering one.
- Git holds the ledger only (`STATE.md`, `BAR.md`, `RUBRIC.md`, verdicts, receipts); frames go to the owner directly. The rounds of one day land that day.
