#!/usr/bin/env python3
"""studio — the lead's one tool for the feature pipeline. Every command prints a digest of a few lines.

  studio.py digest                         the pipeline in <= 15 lines (also printed at every session start / compact)
  studio.py plan CODE DESIGN.md [--dry-run] check the design, commit the contract, make one tree and one brief per package
  studio.py launch CODE                    the Agent(...) lines for the packages still to launch
  studio.py accept CODE[-PKG] [done|wip|stuck|refused] [FRAME...]   close a run: spend, tree, ownership, frames, stall
  studio.py merge CODE [CODE...]           merge the accepted packages into the land tree (ownership re-proven, the
                                           scenario shoots every «Тогда [кадр]» of the design)
  studio.py built ok|fail [note]           the batch build's verdict for every feature at stage `build`
  studio.py ratchet TREE                   play every scenario of the tree that has a `Порог` step (no agent); the
                                           verdict goes to limits.STUDIO_HOME/ratchet-<head>.txt (a row as each
                                           scenario ends, the first line ИДЁТ until the verdict; progress record
                                           `ratchet`; a run the PC slept through is a СОН row and is played again)
  studio.py passed CODE                    acceptance is GREEN -> stage `land`: the feature's scenario result is PASS
                                           and newer than the build, and the ratchet of this head is green
  studio.py failed CODE [note]             acceptance is red: one try on the feature's subject (its scenario path) is
                                           counted; `failed CODE Scenarios/….scn "cause"` for a fix that is no feature
  studio.py topic [seed Scenarios/….scn N] tries per subject; seed sets the tries of attempts made before the counter
  studio.py landed CODE                    the branches are in dev: trees and branches removed, the design archived
                                           (limits.ARCHIVE), card queued as done with the Wiki line
  studio.py drop CODE[-PKG] "reason"       take a feature (or one not started package) out of flight honestly: a try is
                                           counted, its branches are tagged archive/<name> and deleted on origin
  studio.py board                          ONE batched request for the board agent (all queued card updates)
  studio.py night on [HH:MM] | off         night mode (ceiling and floor from limits)
  studio.py wait FILE [--marker TEXT]      block <= limits.WAIT_SLICE s on a background job's output file
  studio.py report                         spend and lead-time per tag
  studio.py observe [record "<line>"]       the process observer's facts; record closes its run (owner 12-01)
  studio.py migrate [--dry-run]            one-time move of the old ~/.claude state files into limits.STUDIO_HOME

Replaces ~/.claude/tools/accept.sh, ledger.py, process_event.py and .claude/tools/night_mode.sh.
Errors are values: a refused command prints the reason and exits 2; nothing is half-applied silently.
"""
import csv
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import limits
import pipeline as P
import progress  # the progress record of `ratchet` (STUDIO-PANEL-UX)

for _stream in (sys.stdout, sys.stderr):
    _stream.reconfigure(encoding="utf-8")

HERE = os.path.dirname(os.path.abspath(__file__))
CARD_OF_STAGE = {"design": "В работе", "code": "В работе", "review": "На проверке", "build": "На проверке",
                 "accept": "На проверке", "land": "На проверке", "done": "Сделано", "dropped": "Заблокировано"}


def refuse(text):
    print("[studio] ОТКАЗ: " + text)
    sys.exit(2)


event = P.event


def free_gb():
    root = limits.WORKTREE_ROOT if os.path.isdir(limits.WORKTREE_ROOT) else os.path.dirname(limits.WORKTREE_ROOT) or "."
    try:
        return shutil.disk_usage(root).free / 1024 ** 3
    except OSError:
        return 0.0


# ---- plan -----------------------------------------------------------------------------------------------------------
def brief_text(code, letter, pk, design, contract, then, base):
    return "\n".join([
        f"# {code}-{letter} — {pk['name']}", "", "## Дизайн", design, "", "## Пакет",
        f"Код: {code}-{letter}", f"Дерево: {pk['tree']} (ветка {pk['branch']}, от коммита контракта {base[:9]})",
        "Файлы: " + ", ".join(pk["files"]),
        "Закрывает: " + ", ".join(pk.get("closes") or []),
        *(["Читает (только эти строки): " + ", ".join(f"{f}:" + ";".join(f"{a}-{b}" for a, b in r) for f, r in pk["reads"].items())]
          if pk.get("reads") else []),
        "Контракт (не править): " + (", ".join(contract) if contract else "нет общих заголовков"), "",
        "## Сценарий", *then, "", *SPEND(),
        "## Сделать",
        f"1. Раздел «### Пакет {letter}» из «## Порядок» дизайна целиком: в своём дереве, только в своих файлах.",
        f"2. Коммит «wip: {code}-{letter} код готов», push ветки; в отчёте — каждое отличие строки «Закрывает»: закрыто (file:line) или нет и почему; "
        "строки NEEDS/CONTRACT-BREAK, если были.", "", *CHAIN(f"{code}-{letter}", pk["branch"], pk["tree"], pk["brief"])])


def SPEND():
    """Lead 11-27: the spend conditions travel inside every package brief (numbers: limits.py)."""
    return ["## Расход",
            f"- Читаешь не больше limits.PACKAGE_READ_CHARS ({limits.PACKAGE_READ_CHARS // 1000}k знаков) своих файлов; "
            "файлы длиннее 2000 строк — только диапазонами по grep, никогда целиком.",
            f"- Контекст {limits.CONTEXT_MAX[1] // 1000}k: остаётся limits.CONTEXT_FINISH_CALLS ({limits.CONTEXT_FINISH_CALLS}) "
            "вызовов — коммит, push, REMAINDER.md (файл:строка, «## NEXT»); дальше свежий агент.",
            "- Не собираешь, не ждёшь опросом, не запускаешь лишних агентов.", ""]


def CHAIN(code, branch, tree, brief):
    """Owner 11-27: the worker owns its task to acceptance; the lead wakes once, at its report."""
    return ["## Цепочка (ты ведёшь задачу до приёма; лид просыпается один раз — на твой отчёт)",
            "1. Код, коммит «wip: <КОД> код готов», push.",
            f'2. Agent(subagent_type: "reviewer", prompt: "You are agent {code}-REV. Review branch {branch} in {tree} against {brief}; '
            'ACCEPT or RETURN with at most 2 defects.") — на переднем плане, не run_in_background (limits.CHAIN_REVIEWS).',
            "3. RETURN или MINOR — чини в этом же заходе, коммит, push; второго ревью нет (владелец 11-27).",
            f"4. python .claude/tools/studio.py accept {code} done|stuck",
            f"5. Отчёт — не больше {limits.REPORT_MAX_LINES} непустых строк (limits.REPORT_MAX_LINES): вердикт последнего ревью, коммит, что докажет только сборка пачки или кадр; одна строка на отличие, остальное в файл.", ""]


def launch_line(code, letter, pk):
    return (f'Agent(subagent_type: "engineer", run_in_background: true, description: "{code}-{letter}", '
            f'prompt: "You are agent {code}-{letter}. Your brief: {pk["brief"]}. Read it first; it is the whole task. You own the chain: code, your reviewer, your fixes, accept. '
            f'Tree: {pk["tree"]}.")')


def instrument_refusal(design):
    """AUDIT-3 #4: `plan` checks a design with the same function the launch guard uses (guard_launch.instrument_refusal):
    a defect design (`Дефект:`) rests on an instrument of its kind, new work on a GOALS.md feature (`Фича:`)."""
    import guard_launch
    why = guard_launch.instrument_refusal("architect", "", open(design, encoding="utf-8").read())
    return f"дизайн {design}: {why}" if why else None


# Audit 12-08 Н6: what may not ship is checked on the branch at accept, whatever the commit subjects say (the wip hole).
HANDIN_CODE = re.compile(r"^(Desert|Editor|Runtime|Server|Tools)/.*\.(cpp|hpp|h|inl|mm|glslh|shader|lua)$")
HANDIN = [(re.compile(p), why) for p, why in (
    (r"\b(TODO|FIXME|XXX|HACK)\b", "TODO/заглушка"),
    (r"\b(LEGACY|Legacy|DEPRECATED|Deprecated)\b|#\s*if(?:def)?\s+\w*LEGACY", "legacy-путь (миграция данных — сразу, навык desert-engine-dev)"),
    (r"\bstd::(thread|jthread|async)\b", "сырой поток (JobSystem, навык desert-engine-dev)"),
    (r"\bstatic\s+[\w:<>]+\s*&\s*(Get|Instance|Get\w*Instance)\s*\(\s*\)", "новый синглтон"),
)]


def handin_refusal(code):
    """The added lines of the package branch since its base, ThirdParty and .gitmodules, and the architecture census."""
    s = P.load()
    feat_code, letter = P.split_code(s, code)
    pk = s["features"][feat_code]["packages"][letter] if letter else None
    tree = pk["tree"] if pk else f"{limits.WORKTREE_ROOT}/{code}"
    if not os.path.isdir(tree):
        return None
    # the package's own lines: against its feature's contract when it has one (a feature stacked on an unlanded land
    # branch would otherwise answer for the whole land branch, 12-15 SMEAR-HUNT), else against trunk
    fbase = s["features"][feat_code].get("base", "") if letter else ""
    rc, base = (0, fbase) if fbase else P.git(tree, "merge-base", limits.TRUNK, "HEAD")
    if rc or not base:
        return None
    errs, path = [], ""
    for line in P.git(tree, "diff", "-U0", "--no-color", base, "HEAD")[1].splitlines():
        if line.startswith("+++ "):
            path = line[6:] if line.startswith("+++ b/") else ""
        elif line.startswith("+") and HANDIN_CODE.match(path):
            errs += [f"{path}: {why}: {line[1:].strip()[:80]}" for rx, why in HANDIN if rx.search(line[1:])]
    for name in P.git(tree, "diff", "--name-only", base, "HEAD")[1].split():
        # The license notice is the record a new dependency must leave, not a ThirdParty change.
        if (name.startswith("ThirdParty/") and name != "ThirdParty/THIRD_PARTY_LICENSES.md") or name == ".gitmodules":
            errs.append(f"{name}: ThirdParty и .gitmodules в сдаче не меняются (CLAUDE.md «Hard rules»)")
    census = os.path.join(tree, "scripts", "Dev", "arch_census.py")
    if os.path.isfile(census):
        r = subprocess.run([sys.executable, census], cwd=tree, capture_output=True, text=True, encoding="utf-8",
                           errors="replace")
        if r.returncode == 2:
            errs += [l.strip() for l in r.stdout.splitlines() if "RISE" in l][:4] or ["arch_census: FAILED"]
    if not errs:
        return None
    return (f"{code}: сдача «done» не принимается — в ветке:\n  - " + "\n  - ".join(errs[:8]) +
            "\nУбери это в ветке и сдай снова; не успеваешь — studio.py accept " + code + " wip.")


def cmd_plan(args):
    dry = "--dry-run" in args
    args = [a for a in args if a != "--dry-run"]
    # observer 12-01: a continuation of an unlanded feature is cut from the head that carries its code, not the trunk
    trunk = limits.TRUNK
    if "--base" in args and args.index("--base") + 1 < len(args):
        i = args.index("--base")
        trunk = args[i + 1]
        args = args[:i] + args[i + 2:]
    if len(args) != 2:
        refuse("studio.py plan CODE DESIGN.md [--base REF] [--dry-run]")
    code, design = args[0], os.path.abspath(args[1]).replace("\\", "/")
    errs = P.design_errors(design)
    if errs:
        refuse(f"дизайн {design} не планируется:\n  - " + "\n  - ".join(errs))
    why = instrument_refusal(design)
    if why:
        refuse(why)
    d = P.parse_design(design)
    s = P.load()
    if code in P.in_flight(s):
        refuse(f"{code} уже в полёте (стадия {s['features'][code]['stage']}): studio.py digest")
    why = P.plan_refusal(s, code, d["text"])
    if why:
        refuse(why)
    if free_gb() < limits.MIN_FREE_DISK_GB:
        refuse(f"на диске {limits.WORKTREE_ROOT} свободно {free_gb():.1f} ГБ < limits.MIN_FREE_DISK_GB")
    packages = {}
    for letter, p in sorted(d["packages"].items()):
        packages[letter] = {"name": p["name"], "files": p["files"], "closes": p["closes"], "reads": p.get("reads") or {}, "tree": f"{limits.WORKTREE_ROOT}/{code}-{letter}",
                            "branch": f"task/{code}-{letter}", "brief": f"{limits.BRIEFS}/{code}-{letter}-BRIEF.md",
                            "state": "planned", "head": "", "stall": 0, "strays": []}
    if dry:
        print(f"[studio] {code}: план годен — контракт {len(d['contract'])} файл(ов), пакетов {len(packages)}: " +
              "; ".join(f"{l} {p['name']} ({len(p['files'])} шаблонов)" for l, p in packages.items()))
        return
    land = limits.LAND_TREE
    P.git(land, "fetch", "origin", "dev", "--quiet")
    rc, base = P.git(land, "rev-parse", trunk)
    if rc:
        refuse(f"нет {trunk} в {land}: {base}")
    os.makedirs(limits.WORKTREE_ROOT, exist_ok=True)
    branch = f"task/{code}"
    if d["contract"]:
        ctree = f"{limits.WORKTREE_ROOT}/{code}-contract"
        rc, out = P.git(land, "worktree", "add", ctree, "-b", branch, trunk)
        if rc:
            refuse(f"дерево контракта не создано: {out[-300:]}")
        for rel in d["contract"]:
            dst = os.path.join(ctree, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(os.path.join(P.contract_dir(design), rel), dst)
        P.git(ctree, "add", "--", *d["contract"])
        rc, out = P.git(ctree, "commit", "-m", f"contract: {code} - the shared headers every package builds against")
        if rc:
            refuse(f"коммит контракта не прошёл (заголовки совпадают с dev?): {out[-300:]}; дерево {ctree} оставлено")
        _, base = P.git(ctree, "rev-parse", "HEAD")
        P.git(land, "worktree", "remove", ctree)
    else:
        rc, out = P.git(land, "branch", branch, trunk)
        if rc:
            refuse(f"ветка {branch} не создана: {out[-300:]}")
    os.makedirs(limits.BRIEFS, exist_ok=True)
    for letter, pk in packages.items():
        rc, out = P.git(land, "worktree", "add", pk["tree"], "-b", pk["branch"], branch)
        if rc:
            refuse(f"дерево {pk['tree']} не создано: {out[-300:]} (уже созданное оставлено; повтори после исправления)")
        with open(pk["brief"], "w", encoding="utf-8") as f:
            f.write(brief_text(code, letter, pk, design, d["contract"], d["then"], base))
    with P.locked() as s:
        s["features"][code] = {"stage": "code", "t": time.time(), "design": design, "base": base, "branch": branch,
                               "contract": d["contract"], "packages": packages, "note": ""}
        scn = P.scenario_of(d["text"])
        if scn:
            P.topic_record(s, scn, code, P.cause_of(d["text"]), "open", d["text"])
        P.queue_board(s, code, "В работе", f"дизайн {design}; пакетов {len(packages)}; ветка {branch}")
    event("plan", code, "", f"packages={len(packages)}")
    print(f"[studio] {code}: контракт {base[:9]} ({len(d['contract'])} файл(ов)), пакетов {len(packages)}. Запусти ВСЕ одним "
          "сообщением:")
    for letter, pk in packages.items():
        print(launch_line(code, letter, pk))


def cmd_launch(args):
    s = P.load()
    feat = s["features"].get(args[0] if args else "")
    if not feat:
        refuse("studio.py launch CODE — такой фичи в полёте нет")
    todo = [(l, pk) for l, pk in sorted(feat["packages"].items()) if pk["state"] == "planned"]
    for letter, pk in todo:
        print(launch_line(args[0], letter, pk))
    if not todo:
        print(f"[studio] {args[0]}: незапущенных пакетов нет")


# ---- accept ---------------------------------------------------------------------------------------------------------
def spend_row(code, kind, outcome, aid):
    """One ledger row from the agent's transcript (agent_spend.analyse); the text of the failure when there is none."""
    try:
        import agent_spend
    except ImportError as e:
        return None, f"agent_spend.py не загружен: {e}"
    hits = glob.glob(os.path.expanduser(f"~/.claude/projects/*/*/subagents/agent-{aid}.jsonl"))
    if not hits:
        return None, f"нет транскрипта агента {aid}"
    n, rows, totals, _ = agent_spend.analyse(max(hits, key=os.path.getsize))
    cost = lambda r: 5 * r["out"] + 1.25 * (r["added"] + r["rebuilt"]) + 0.1 * r["carried"]
    total = sum(cost(r) for r in rows.values()) or 1
    share = lambda *names: round(100 * sum(cost(rows[k]) for k in rows if any(k.startswith(x) for x in names)) / total)
    denies = 0
    try:
        with open(limits.GUARD_LOG, encoding="utf-8", errors="replace") as f:
            denies = sum(1 for line in f if aid in line and '"deny"' in line)
    except OSError:
        pass
    row = {"code": code, "kind": kind, "outcome": outcome, "requests": n, "cost_units": int(total),
           "rebuilt_after_expiry": totals["rebuilt"], "search_pct": share("Bash: search", "Grep", "Glob"),
           "read_pct": share("Bash: read", "Read"), "build_pct": share("Bash: build"),
           "explore_calls": rows.get("Agent", {}).get("calls", 0), "guard_calls_logged": 0, "guard_denies": denies,
           "agent_id": aid}
    new = not os.path.exists(limits.LEDGER)
    os.makedirs(limits.STUDIO_HOME, exist_ok=True)
    with open(limits.LEDGER, "a", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=list(row))
        if new:
            w.writeheader()
        w.writerow(row)
    return row, ""


def frame_lines(frames):
    out = []
    for f in frames:
        if not os.path.isfile(f):
            out.append(f"frame MISSING: {f}")
            continue
        size, age = os.path.getsize(f), (time.time() - os.path.getmtime(f)) / 60
        dims = "?"
        try:
            from PIL import Image
            dims = "%dx%d" % Image.open(f).size
        except Exception:  # no PIL or not an image: the size line still tells
            pass
        out.append(f"frame {os.path.basename(f)}: {dims} {size // 1024} KB, {age:.0f} min old" +
                   (" LIKELY BLANK" if size < limits.BLANK_FRAME_BYTES else ""))
    return out


def latest_run(code):
    """The scenario's latest run directory: the `scn-latest` symlink, or on Windows without symlink rights the
    `scn-latest.txt` pointer play_scenario.py writes instead (12-01: reading only the symlink made every Windows
    ratchet line «no result.txt»); "" when it never ran."""
    frames = f"{limits.SCRATCH}/{code}/frames"
    if os.path.isdir(f"{frames}/scn-latest"):
        return f"{frames}/scn-latest"
    try:
        with open(f"{frames}/scn-latest.txt", encoding="utf-8") as f:
            run = f.readline().strip()
    except OSError:
        return ""
    return run if os.path.isdir(run) else ""


def scenario_lines(code):
    scn = latest_run(code)
    if not scn:
        return [f"scenario: НЕТ прогона play_scenario.py для {code} — видимое не доказано"]
    out = []
    try:
        out.append("scenario: " + open(os.path.join(scn, "result.txt"), encoding="utf-8", errors="replace").read().strip()[:200])
        for line in open(os.path.join(scn, "index.txt"), encoding="utf-8", errors="replace").read().splitlines()[:8]:
            name, _, what = line.partition("\t")
            if name:
                out.append(f"  look: {scn}/{name} — {what}")
    except OSError as e:
        out.append(f"scenario: {scn} не читается ({e})")
    return out


def cmd_accept(args):
    if not args:
        refuse("studio.py accept CODE[-PKG] [done|wip|stuck|refused] [FRAME...]")
    code = args[0]
    outcome = args[1] if len(args) > 1 and not os.path.exists(args[1]) else "done"
    frames = [a for a in args[1:] if a != outcome]
    if outcome == "done":
        why = handin_refusal(code)
        if why:
            refuse(why)
    out = []
    with P.locked() as s:
        aid, run = P.run_of(s, code)
        feat_code, letter = P.split_code(s, code)
        pk = s["features"][feat_code]["packages"][letter] if letter else None
        tree = pk["tree"] if pk else f"{limits.WORKTREE_ROOT}/{code}"
        kind = (run or {}).get("type") or "fix"
        if os.path.isfile(os.path.join(tree, "REMAINDER.md")):
            outcome = "wip"  # SPEND-2X: the run was closed by the call/context cap; its package is not done
        if aid:
            row, why = spend_row(code, kind, outcome, aid)
            out.append(f"{code} {outcome}: {row['cost_units'] / 1e6:.2f}M units, {row['requests']} req, read {row['read_pct']}% "
                       f"search {row['search_pct']}%, guard denies {row['guard_denies']}" if row else f"ledger: {why}")
            run["accepted"] = time.time()
            run["t1"] = run.get("t1") or time.time()
            run["outcome"] = outcome
        else:
            out.append(f"{code}: захода с таким кодом в реестре нет (запуск шёл мимо хука?) — принимаю только дерево")
        head = ""
        if os.path.isdir(tree):
            _, br = P.git(tree, "branch", "--show-current")
            _, head = P.git(tree, "rev-parse", "HEAD")
            _, when = P.git(tree, "log", "-1", "--format=%h %cr")
            rc, unp = P.git(tree, "rev-list", "--count", f"origin/{br}..HEAD")
            _, dirty = P.git(tree, "status", "--porcelain", "--untracked-files=no")
            out.append(f"tree {os.path.basename(tree)}: {br} @ {when}, unpushed {'not-on-origin' if rc else unp}, "
                       f"dirty {len([l for l in dirty.splitlines() if l.strip()])}")
        rem = tree + "/REMAINDER.md"
        if os.path.isfile(rem):  # SPEND-2X: the run hit limits.FEATURE_CALLS / CONTEXT_MAX; the rest goes to a fresh, small context
            outcome = "wip"
            out.append(f"REMAINDER.md в {tree}: свежий агент с тем же брифом, остаток — первым чтением. Запуск:")
            out.append(launch_line(feat_code, letter, pk).replace("Read it first;", f"Read it, then {rem} (the rest of the work; delete it in your first commit);")
                       if pk else f'Agent(subagent_type: "fixer", run_in_background: true, prompt: "You are agent {code}. Your brief: '
                                   f'{limits.BRIEFS}/{code}-BRIEF.md. Then {rem}: the rest of the work; delete it in your first commit.")')
        stalls = s.setdefault("stalls", {})
        st = stalls.setdefault(code, {"head": "", "n": 0})
        st["n"] = st["n"] + 1 if outcome == "stuck" or (head and head == st["head"]) else 0
        st["head"] = head or st["head"]
        if st["n"] >= limits.STALL_PASSES:
            out.append(f"STALLED {code}: {st['n']} сдачи без нового коммита — следующий запуск только с «## Пересмотр» в брифе")
        status, clean = ("На проверке" if outcome == "done" else "В работе"), True
        if pk:
            bad, stray = P.ownership(s, feat_code, letter)
            pk["strays"], pk["head"] = stray, head
            if bad:
                clean = False
                out.append("ВЛАДЕНИЕ НАРУШЕНО: " + ", ".join(f"{f} ({'контракт' if o == 'contract' else 'пакет ' + o})" for f, o in bad[:6]) +
                           " — вернуть агенту, слияние откажет")
            if stray:
                out.append(f"вне плана владения ({len(stray)}): " + ", ".join(stray[:6]) + " — впиши владельца в дизайн или верни")
            pk["state"] = "accepted" if outcome == "done" and clean else "planned"
            feat = s["features"][feat_code]
            if all(p["state"] in ("accepted", "dropped") for p in feat["packages"].values()) and feat["stage"] == "code":
                feat["stage"] = "review"
                out.append(f"{feat_code}: все пакеты приняты (ревью прошло в цепочке пакета) → python .claude/tools/land_batch.py start <лог> <КОДЫ пачки> (merge, сборка, ratchet, строка приёмки)")
            left = [l for l, p in feat["packages"].items() if p["state"] not in ("accepted", "dropped")]
            P.queue_board(s, feat_code, CARD_OF_STAGE[feat["stage"]],
                          f"пакет {letter} {outcome}" + (f"; осталось пакетов: {' '.join(left)}" if left else "; код весь, ждёт ревью/сборки"))
        else:
            P.queue_board(s, code, status, f"заход {outcome}" + (f", {head[:9]}" if head else ""))
        n, age = P.board_debt(s)
    event("wip" if outcome == "wip" else "done", code, aid or "", "")
    out += frame_lines(frames) + scenario_lines(code)
    out.append(f"доска: в очереди {n} (пачка при limits.BOARD_BATCH = {limits.BOARD_BATCH}) — studio.py board")
    print("\n".join(out))


# ---- merge / build / accept / land ----------------------------------------------------------------------------------
# ---- gates: green acceptance, the ratchet suite, the subject of a feature (PROCESS-GATES G2, G4-G6) -----------------
def build_stamp(land):
    """When the tree's editor was built (the newest config, as play_scenario.py picks it); 0 = no build."""
    exe = ".exe" if os.name == "nt" else ""
    return max((os.path.getmtime(p) for p in glob.glob(f"{land}/build/Bin/*/Editor{exe}")), default=0)


def result_of(scn):
    """(first line of result.txt, its mtime) of the scenario's latest run; ("", 0) when it never ran."""
    run = latest_run(os.path.splitext(os.path.basename(scn))[0])
    path = f"{run}/result.txt"
    try:
        if not run:
            return "", 0
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.readline().strip(), os.path.getmtime(path)
    except OSError:
        return "", 0


RATCHET_RUNNING = "ИДЁТ"  # the first line of a ratchet file whose verdict is not written yet (a run in progress or cut)


def ratchet_path(land):
    _, head = P.git(land, "rev-parse", "--short=9", "HEAD")
    return f"{limits.STUDIO_HOME}/ratchet-{head}.txt"


def subject_of(feat):
    """(scenario path, cause line) of a feature's design - its subject in the topics map; ("", "") without one."""
    try:
        with open(feat.get("design") or "", encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return "", ""
    return P.scenario_of(text) or "", P.cause_of(text)


def green_refusal(feat):
    """G4: why the feature is not accepted yet, else None. A design over the wrapper only has no scenario."""
    try:
        d = P.parse_design(feat.get("design") or "")
    except OSError:
        return f"дизайн {feat.get('design')} не читается"
    if P.tooling(d):
        return None
    land = limits.LAND_TREE
    built = build_stamp(land)
    if not built:
        return f"в {land} нет собранного редактора"
    if not d["scenarios"]:
        return "дизайн не называет сценарий в «## Приёмка»"
    for scn in d["scenarios"]:
        res, when = result_of(scn)
        if not res:
            return f"{scn} не сыгран: python scripts/Dev/oasis.py run {land} {scn}"
        if not res.startswith("PASS"):
            return f"{scn}: {res[:160]}"
        if when < built:
            return f"{scn}: прогон старше сборки пачки — сыграй на этой сборке"
    path = ratchet_path(land)
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            verdict = f.readline().strip()
        if verdict.startswith(RATCHET_RUNNING):
            return f"ратчет {path} не окончен ({verdict[:80]}): дождись его или сыграй заново"
        if os.path.getmtime(path) < built:
            return f"ратчет {path} старше сборки: python .claude/tools/studio.py ratchet {land}"
    except OSError:
        return f"ратчет на этой сборке не сыгран: python .claude/tools/studio.py ratchet {land} (в фоне)"
    if not verdict.startswith("PASS"):
        broken = ratchet_regressions(path)
        if broken:
            return f"ратчет красный ({path}): {', '.join(broken)[:160]} — пачка сломала закрытую жалобу"
    return None


def ratchet_rows(path):
    """{scenario: verdict} of one ratchet file (lines 'scenario<TAB>minutes<TAB>verdict')."""
    rows = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            cells = line.rstrip("\r\n").split("\t")
            if len(cells) >= 3 and cells[0].endswith(".scn"):
                rows[cells[0]] = cells[2]
    return rows


def ratchet_regressions(path):
    """Scenarios red in this ratchet that were green in the previous one. A scenario red before the batch is the
    open complaint of its own feature, not a regression of this batch; with no previous ratchet every red counts."""
    now = ratchet_rows(path)
    older = sorted((q for q in glob.glob(f"{limits.STUDIO_HOME}/ratchet-*.txt")
                    if os.path.normcase(q) != os.path.normcase(path) and os.path.getmtime(q) < os.path.getmtime(path)),
                   key=os.path.getmtime)
    red = [scn for scn, v in now.items() if not v.startswith("PASS")]
    if not older:
        return red
    before = ratchet_rows(older[-1])
    return [scn for scn in red if before.get(scn, "PASS").startswith("PASS")]


def suite_refusal(land, feats):
    """G6: a merged feature's scenario can go red on its own, and the suite of thresholds never shrinks."""
    for code, feat in sorted(feats.items()):
        if feat.get("t", 0) < P.gates_since():
            continue
        try:
            d = P.parse_design(feat.get("design") or "")
        except OSError:
            return f"{code}: дизайн {feat.get('design')} не читается"
        bare = [scn for scn in d["scenarios"] if not P.has_threshold(os.path.join(land, scn))]
        if bare:
            return f"{code}: в сценарии {', '.join(bare)} нет ни одного шага «Порог <кадр> <метрика> <оп> <число>»"
    have, was = P.ratchet_count(land, "HEAD"), P.ratchet_count(land, limits.TRUNK)
    if have is None or was is None:
        return f"шаги «Порог» не сосчитаны (git grep в {land}, HEAD и {limits.TRUNK})"
    if have < was:
        return f"шагов «Порог» в дереве {have} < {was} в {limits.TRUNK}: набор закрытых жалоб только растёт"
    return None


def archive_branches(feat):
    """A dropped feature leaves the unlanded list but its work is kept: every branch is tagged archive/<name>, the tag
    pushed, and only then the branch deleted on origin. Returns (tags, what could not be done)."""
    land, tags, left = limits.LAND_TREE, [], []
    for br in [feat["branch"]] + [p["branch"] for p in feat["packages"].values()]:
        ref = next((r for r in (br, "origin/" + br)
                    if P.git(land, "rev-parse", "--verify", "--quiet", r + "^{commit}")[0] == 0), "")
        if not ref:
            continue  # never created or already removed
        _, sha = P.git(land, "rev-parse", "--short=9", ref)
        tag = "archive/" + br.split("/", 1)[-1]
        rc, at = P.git(land, "rev-parse", "--short=9", "--verify", "--quiet", f"refs/tags/{tag}^{{commit}}")
        if rc == 0 and at != sha:
            tag += "-" + sha  # an earlier attempt under the same code keeps its own tag
        if (rc != 0 or at != sha) and P.git(land, "tag", tag, ref)[0] != 0:
            left.append(f"{br}: тег {tag} не создан — ветка оставлена")
            continue
        rc, out = P.git(land, "push", "origin", f"refs/tags/{tag}")
        if rc:
            left.append(f"{br}: тег {tag} не отправлен ({out[-120:]}) — ветка на origin оставлена")
            continue
        tags.append(tag)
        if P.git(land, "rev-parse", "--verify", "--quiet", f"refs/remotes/origin/{br}")[0] == 0:
            rc, out = P.git(land, "push", "origin", "--delete", br)
            if rc:
                left.append(f"{br}: на origin не удалена ({out[-120:]})")
    return tags, left


def cmd_merge(args):
    if not args:
        refuse("studio.py merge CODE [CODE...]")
    land = limits.LAND_TREE
    if os.path.exists(os.path.join(land, ".git", "MERGE_HEAD")):
        refuse(f"в {land} идёт незаконченное слияние — закончи или отмени его")
    with P.locked() as s:
        for code in args:
            feat = s["features"].get(code)
            if not feat or feat["stage"] not in ("code", "review"):
                refuse(f"{code}: нет такой фичи на стадии code/review")
            waiting = [l for l, p in feat["packages"].items() if p["state"] not in ("accepted", "dropped")]
            if waiting:
                refuse(f"{code}: пакеты не приняты: {' '.join(waiting)} — studio.py accept {code}-<ПАКЕТ>")
            for letter in sorted(feat["packages"]):
                bad, _ = P.ownership(s, code, letter)
                if bad:
                    refuse(f"{code}-{letter}: владение нарушено — {', '.join(f for f, _ in bad[:6])}")
            gaps = P.scenario_gaps(feat)
            if gaps:
                refuse(f"{code}: сценарий не покрывает приёмку дизайна — {'; '.join(gaps[:4])}. Владелец файла сценария "
                       "дописывает шаги одним заходом починки; без кадра утверждение «Тогда» нечем принять")
        merged = []
        for code in args:
            feat = s["features"][code]
            for letter, pk in sorted(feat["packages"].items()):
                if pk["state"] == "dropped":
                    continue
                rc, out = P.git(land, "merge", "--no-ff", "--no-edit", pk["branch"])
                if rc:
                    print(f"[studio] слияние {pk['branch']} остановилось: {out[-400:]}\nвлиты: {' '.join(merged) or 'ничего'}. "
                          "Разреши конфликт руками (пакеты не пересекаются по файлам — конфликт значит чужую правку) и повтори.")
                    sys.exit(2)
                merged.append(pk["branch"])
        why = suite_refusal(land, {c: s["features"][c] for c in args})
        if why:
            print(f"[studio] ОТКАЗ: {why}\nвлиты: {' '.join(merged) or 'ничего'}; стадии не сдвинуты. Допиши шаги «Порог» "
                  f"коммитом в {land} и повтори studio.py merge {' '.join(args)}")
            sys.exit(2)
        for code in args:
            s["features"][code]["stage"] = "build"
            P.queue_board(s, code, "На проверке", "все пакеты влиты, идёт сборка пачки")
            event("merge", code)
    print(f"[studio] влито {len(merged)} веток в {land}. ОДНА сборка пачки (в фоне): "
          f"bash .claude/tools/build_land.sh {land} <лог> ; затем studio.py built ok|fail")


def cmd_built(args):
    if not args or args[0] not in ("ok", "fail"):
        refuse("studio.py built ok|fail [note]")
    with P.locked() as s:
        hit = [c for c, f in s["features"].items() if f["stage"] == "build"]
        for code in hit:
            feat = s["features"][code]
            feat["stage"] = "accept" if args[0] == "ok" else "build"
            feat["note"] = "" if args[0] == "ok" else "сборка красная: " + " ".join(args[1:])[:160]
            event("built-" + args[0], code)
    print(f"[studio] сборка {args[0]}: {' '.join(hit) or 'нет фич на стадии build'}" +
          (" → acceptance по сценариям, затем studio.py passed <КОД>" if args[0] == "ok" else
           " → починка в дереве посадки одним заходом (код <КОД>-FIX), та же сборка ещё раз"))


def cmd_passed(args):
    with P.locked() as s:
        feat = s["features"].get(args[0] if args else "")
        if not feat or feat["stage"] != "accept":
            refuse("studio.py passed CODE — фича должна быть на стадии accept")
        why = green_refusal(feat)
        if why:
            refuse(f"{args[0]}: приёмка не зелёная — {why}. «Код готов» значит «к сборке»; сделано = зелёный сценарий "
                   f"(красный прогон: studio.py failed {args[0]})")
        feat["stage"] = "land"
        event("passed", args[0])
    print(f"[studio] {args[0]}: приёмка пройдена → scripts/Dev/land_dev.sh, затем studio.py landed {args[0]}")


def cmd_failed(args):
    usage = 'studio.py failed CODE [что показал прогон]  |  studio.py failed CODE Scenarios/….scn "причина"'
    if not args:
        refuse(usage)
    code = args[0]
    with P.locked() as s:
        feat = s["features"].get(code)
        if feat:
            scn, cause = subject_of(feat)
            if not scn:
                refuse(f"{code}: дизайн {feat.get('design')} не называет сценарий — темы нет, считать нечего")
            if feat["stage"] in ("accept", "land"):
                feat["stage"], feat["note"] = "accept", ("приёмка красная: " + " ".join(args[1:]))[:200]
        elif len(args) >= 3 and P.scenario_of(args[1]) == args[1]:
            scn, cause = args[1], " ".join(args[2:])
        else:
            refuse(usage)
        P.topic_record(s, scn, code, cause, "failed")
        tries = s["topics"][scn]["tries"]
        event("failed", code, "", scn)
    print(f"[studio] {code}: неудачная попытка по теме {scn} — {tries} из limits.TOPIC_TRIES ({limits.TOPIC_TRIES}). " +
          ("Дальше только gauntlet (BAR.md в тексте) или studio.py drop." if tries >= limits.TOPIC_TRIES else
           "Следующей нужны «Замер: Scenarios/….scn — …», «Шум: a < порог b», новая «Причина: …» и для вида "
           "пиксель/время/цена свежий «Прибор:» (время: `ngfx-capture -n 2` + `ngfx.py passdiff ... --out`; "
           "цена: GPU trace; limits.DEFECT_KINDS)."))


def cmd_topic(args):
    if len(args) == 3 and args[0] == "seed" and args[2].isdigit() and P.scenario_of(args[1]) == args[1]:
        with P.locked() as s:
            t = P.topic(s, args[1])
            t["tries"] = int(args[2])
            t["log"].append({"code": "", "outcome": "seed", "cause": f"tries = {args[2]}", "t": int(time.time())})
        print(f"[studio] тема {args[1]}: попыток {args[2]} (limits.TOPIC_TRIES = {limits.TOPIC_TRIES})")
        return
    if args:
        refuse("studio.py topic [seed Scenarios/<Подсистема>/<КОД>.scn N]")
    topics = P.load()["topics"]
    for scn, t in sorted(topics.items()):
        print(f"{scn}: попыток {t['tries']}/{limits.TOPIC_TRIES}" + (f", в полёте {' '.join(t['open'])}" if t["open"] else "") +
              (f", причины: {' | '.join(c[:50] for c in t['causes'][-3:])}" if t["causes"] else ""))
    if not topics:
        print("[studio] тем нет")


def base_red(tree, scn):
    """The run folder of a red run of SCN played on the batch's dev base (a commit on origin/dev not older than the
    merge-base of TREE), or "" - the ratchet then counts the red as old, not as this batch's regression (12-16: four
    reds were triaged by hand against a dev build). Runs record their commit in tree.txt (play_scenario)."""
    _, base = P.git(tree, "merge-base", "HEAD", "origin/dev")
    base = base.strip()
    if not base:
        return ""
    stem = os.path.splitext(os.path.basename(scn))[0]
    scratch = os.environ.get("DESERT_SCRATCH") or os.path.join(os.path.dirname(limits.REPO), "DesertEngine-scratch")
    for run in sorted(glob.glob(os.path.join(scratch, stem, "frames", "scn-*")), reverse=True):
        try:
            with open(os.path.join(run, "tree.txt"), encoding="utf-8") as f:
                head = f.readline().split("\t")[1].strip()
            with open(os.path.join(run, "result.txt"), encoding="utf-8", errors="replace") as f:
                verdict = f.readline()
        except (OSError, IndexError):
            continue
        on_dev = P.git(tree, "merge-base", "--is-ancestor", head, "origin/dev")[0] == 0
        if on_dev and P.git(tree, "merge-base", "--is-ancestor", base, head)[0] == 0:
            return run.replace("\\", "/") if not verdict.startswith("PASS") else ""
    return ""


def cmd_ratchet(args):
    if len(args) != 1 or not os.path.isdir(os.path.join(args[0], "Scenarios")):
        refuse("studio.py ratchet TREE — дерево со сборкой и папкой Scenarios/")
    tree = os.path.abspath(args[0]).replace("\\", "/")
    scns = [p.replace("\\", "/") for p in sorted(glob.glob(f"{tree}/Scenarios/**/*.scn", recursive=True))
            if P.has_threshold(p)]
    # A closed complaint is committed: an uncommitted probe (a knock-out, a lead experiment) is no ratchet step.
    _, tracked = P.git(tree, "ls-files", "--", "Scenarios")
    tracked = {f"{tree}/{line.strip()}" for line in tracked.splitlines()}
    scns = [s for s in scns if s in tracked]
    # Owner 12-16: the ratchet guards what was green, nothing else. A scenario that never passed is an open complaint,
    # not a regression guard - playing it only costs hours; it blocks nothing, its own fix plays it.
    green = set()
    for past in glob.glob(f"{limits.STUDIO_HOME}/ratchet-*.txt"):
        with open(past, encoding="utf-8", errors="replace") as f:
            green |= {line.split("\t")[0] for line in f if "\tPASS" in line}
    scns = [s for s in scns if s[len(tree) + 1:] in green]
    # A knockout (-KO, -KO2 ...) is a hunt's diagnostic: it switches a mechanism off on purpose, so it guards nothing;
    # 12-16 it was 20 of the ratchet's 67 minutes.
    scns = [s for s in scns if not re.search(r"-KO\d*$", os.path.splitext(os.path.basename(s))[0])]
    # A scenario already played on this very build (an interrupted ratchet, a sleep) is not played again.
    bins = glob.glob(f"{tree}/build/Bin/*/*.exe") + glob.glob(f"{tree}/build/Bin/*/*.dll")
    built_at = max((os.path.getmtime(b) for b in bins), default=time.time())
    if os.name == "nt":  # the whole suite outlives the idle timeout; a sleeping PC hangs the run (12-01)
        import ctypes
        ctypes.windll.kernel32.SetThreadExecutionState(0x80000000 | 0x00000001)
    os.makedirs(limits.STUDIO_HOME, exist_ok=True)
    path = ratchet_path(tree)
    # The verdict line comes last; until then the first line says the ratchet runs, and every row is appended the
    # moment its scenario ends (12-16: 11 of 62 played, not one row on disk - neither the page nor the lead saw them).
    with open(path, "w", encoding="utf-8") as f:
        f.write(f"{RATCHET_RUNNING}: ратчет из {len(scns)} сценариев не окончен, ниже - сыгранные "
                f"(pid {os.getpid()})\n")
    rows, red = [], []

    def row(line):
        rows.append(line)
        with open(path, "a", encoding="utf-8") as f:
            f.write(line + "\n")

    outs = os.path.join(limits.SCRATCH, "ratchet-out")
    with progress.Record("ratchet", "ratchet " + os.path.basename(tree), tree=tree) as rec:
        rec.plan([s[len(tree) + 1:] for s in scns])
        awake_all = progress.awake_s()
        for k, scn in enumerate(scns, 1):
            rel = scn[len(tree) + 1:]
            rec.item(k, rel)
            res, when = result_of(scn)
            awake = slept = 0.0
            if when > built_at and "HANG" not in res:
                res += "  (уже сыграно на этой сборке)"
            else:
                # A run the PC slept through is played once more: its first pass is a СОН row, never a red (12-15: a
                # 29701 s sleep was a HANG red). The run's output goes to its log, its progress to its own record.
                log = os.path.join(outs, rel + ".log")
                os.makedirs(os.path.dirname(log), exist_ok=True)
                for attempt in (1, 2):
                    t0, a0 = time.time(), progress.awake_s()
                    with open(log, "w", encoding="utf-8") as out:
                        subprocess.run([sys.executable, os.path.join(HERE, "play_scenario.py"), tree, scn],
                                       stdout=out, stderr=subprocess.STDOUT)
                    awake = progress.awake_s() - a0
                    slept = max(0.0, time.time() - t0 - awake)
                    res, when = result_of(scn)
                    if when < t0:
                        res = f"FAIL прогон не оставил result.txt (редактор не стартовал?), вывод: {log}".replace("\\", "/")
                    if slept <= limits.SLEEP_GAP_S or attempt == 2:
                        break
                    row(f"{rel}\t{awake / 60:.1f} мин\tСОН проспано {slept:.0f} с, прогон повторён: {res}")
                    rec.item_done(rel, f"СОН проспано {slept:.0f} с: {res}", awake, slept)
                    rec.item(k, rel)
            if not res.startswith("PASS"):
                old = base_red(tree, scn)
                if old:  # 12-16: red on the batch's own dev base too - an old complaint, not this batch's regression
                    res += f"  (старый красный: на базе dev тоже {old})"
                else:
                    _, last = P.git(tree, "log", "-1", "--format=%h %s", "--", rel)
                    red.append(rel)
                    res += f"  <- последним сценарий менял: {last[:80]}"
            row(f"{rel}\t{awake / 60:.1f} мин\t{res}")
            rec.item_done(rel, res, awake, slept)
        minutes = (progress.awake_s() - awake_all) / 60
        batch = sorted(c for c, f in P.load()["features"].items() if f["stage"] in ("build", "accept"))
        head = (f"FAIL {len(red)}/{len(scns)}: {', '.join(red)}; не садятся: {' '.join(batch) or 'пачка без фич'}" if red
                else f"PASS {len(scns)} scenarios, {minutes:.1f} min")
        if minutes > limits.RATCHET_MINUTES:
            row(f"ДОЛГО: {minutes:.1f} мин > limits.RATCHET_MINUTES ({limits.RATCHET_MINUTES}) — набор сыгран целиком, "
                "сократи шаги самых долгих сценариев")
        tmp = path + ".tmp"  # the verdict replaces the running line in one atomic publish
        with open(tmp, "w", encoding="utf-8") as f:
            f.write("\n".join([head] + rows) + "\n")
        os.replace(tmp, path)
        rec.end("failed" if red else "done", 1 if red else 0, head)
    print(f"[studio] ратчет {head}\n  " + "\n  ".join((red and [r for r in rows if "\tPASS" not in r] or rows[-3:])[:12]) +
          f"\n  весь список: {path}")
    sys.exit(1 if red else 0)


def cmd_landed(args):
    land = limits.LAND_TREE
    with P.locked() as s:
        feat = s["features"].get(args[0] if args else "")
        if not feat:
            refuse("studio.py landed CODE")
        if feat["stage"] != "land":  # audit 12-08 Н4: nothing lands without a recorded acceptance
            refuse(f"{args[0]}: стадия {feat['stage']} — приёмка не записана. Сначала studio.py passed {args[0]} "
                   "(зелёный сценарий), потом посадка.")
        P.git(land, "fetch", "origin", "dev", "--quiet")
        out_of_dev = [pk["branch"] for pk in feat["packages"].values() if pk["state"] != "dropped"
                      and P.git(land, "merge-base", "--is-ancestor", pk["branch"], limits.TRUNK)[0] != 0]
        if out_of_dev:
            refuse(f"{args[0]}: не в {limits.TRUNK}: {' '.join(out_of_dev)} — посадка не закончена")
        _, sha = P.git(land, "rev-parse", "--short=9", limits.TRUNK)
        left = []
        for pk in feat["packages"].values():
            if os.path.isdir(pk["tree"]) and P.git(land, "worktree", "remove", pk["tree"])[0] != 0:
                left.append(pk["tree"])
            P.git(land, "branch", "-d", pk["branch"])
        P.git(land, "branch", "-d", feat["branch"])
        arch = P.archive_design(args[0], feat)
        feat["stage"], feat["landed"] = "done", sha
        scn, _ = subject_of(feat)
        if scn:
            P.topic_record(s, scn, args[0], "", "landed")
        P.queue_board(s, args[0], "Сделано", f"Коммит {sha}; В dev = __YES__" +
                      (f"; дизайн на Вики из {arch}" if arch else "; ДИЗАЙН НЕ НАЙДЕН — на Вики класть нечего"))
        event("landed", args[0], "", sha)
    print(f"[studio] {args[0]}: в dev {sha}; деревья и ветки убраны" +
          (f"; НЕ убраны (грязные, без --force): {' '.join(left)}" if left else "") + ". Карточка — в очереди доски.")


def cmd_drop(args):
    if len(args) < 2:
        refuse('studio.py drop CODE "причина"')
    with P.locked() as s:
        feat = s["features"].get(args[0])
        code, _, letter = args[0].rpartition("-")
        if not feat and code in s["features"] and letter in s["features"][code]["packages"]:
            feat, pk = s["features"][code], s["features"][code]["packages"][letter]  # one package, its work closed elsewhere
            if pk["state"] != "planned":
                refuse(f"{args[0]}: пакет {pk['state']} — снимается только не начатый")
            pk["state"], pk["note"] = "dropped", " ".join(args[1:])[:200]
            if all(p["state"] in ("accepted", "dropped") for p in feat["packages"].values()) and feat["stage"] == "code":
                feat["stage"] = "review"
            event("dropped", args[0])
            print(f"[studio] пакет {args[0]} снят: {pk['note']}; фича {code} -> {feat['stage']}")
            return
        if not feat:
            refuse(f"{args[0]}: такой фичи нет")
        feat["stage"], feat["note"] = "dropped", " ".join(args[1:])[:200]
        scn, cause = subject_of(feat)
        if scn:
            P.topic_record(s, scn, args[0], cause, "dropped")
        P.queue_board(s, args[0], "Заблокировано", "снята с полёта: " + feat["note"])
        event("dropped", args[0])
    tags, left = archive_branches(feat)
    print(f"[studio] {args[0]} снята с полёта" + (f"; попытка по теме {scn} засчитана" if scn else "") +
          f"; в архиве (теги, ветки на origin удалены): {' '.join(tags) or 'нет веток'}" +
          ("\n  НЕ убрано: " + "; ".join(left) if left else "") +
          f"\n  локальные деревья {limits.WORKTREE_ROOT}/{args[0]}-* остались: git worktree remove, когда не нужны")


# ---- board / night / wait / report / migrate ------------------------------------------------------------------------
def cmd_board(_args):
    """The queue goes straight to Notion through notion_board.py (REST, zero model tokens); a sent item leaves the queue."""
    import notion_board
    with P.locked() as s:
        q = list(s["board_queue"])
    if not q:
        print("[studio] очередь доски пуста")
        return
    path = os.path.join(limits.STUDIO_HOME, "board_batch.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump([{"code": x["code"], "status": x["status"], "line": x["line"]} for x in q], f, ensure_ascii=False)
    try:
        notion_board.cmd_apply(path)
        notion_board.cmd_sync()
    except SystemExit:
        refuse("доска не обновлена (строка notion_board выше); очередь оставлена")
    sent = {(x["code"], x["t"]) for x in q}
    with P.locked() as s:
        s["board_queue"] = [x for x in s["board_queue"] if (x["code"], x["t"]) not in sent]
    print(f"[studio] доска: обновлено {len(q)}")


def cmd_night(args):
    with P.locked() as s:
        if args[:1] == ["on"]:
            hh, mm = (args[1].split(":") + ["0"])[:2] if len(args) > 1 else ("8", "0")
            t = time.localtime()
            until = time.mktime((t.tm_year, t.tm_mon, t.tm_mday, int(hh), int(mm), 0, 0, 0, -1))
            s["night_until"] = until if until > time.time() else until + 86400
            print("[studio] ночной режим до " + time.strftime("%d.%m %H:%M", time.localtime(s["night_until"])))
        else:
            s["night_until"] = 0
            print("[studio] ночной режим выключен")


def cmd_wait(args):
    if not args:
        refuse("studio.py wait FILE [--marker TEXT]")
    path, marker = args[0], (args[args.index("--marker") + 1] if "--marker" in args[:-1] else "")
    end, size, still = time.time() + limits.WAIT_SLICE, -1, 0
    state = "ещё идёт"
    while time.time() < end:
        try:
            text = open(path, encoding="utf-8", errors="replace").read()
        except OSError:
            text = ""
        if marker and marker in text:
            state = "маркер найден"
            break
        still = still + 1 if len(text) == size else 0
        size = len(text)
        if not marker and still >= 4:
            state = "вывод не растёт 20 с"
            break
        time.sleep(5)
    tail = "\n".join(text.splitlines()[-5:]) if text else "(пусто)"
    print(f"[studio] {path}: {state}\n{tail[-800:]}")


def cmd_report(_args):
    import collections
    import statistics
    rows = lambda p: list(csv.DictReader(open(p, encoding="utf-8"))) if os.path.exists(p) else []
    evs, led = rows(limits.EVENTS), {r["agent_id"]: r for r in rows(limits.LEDGER)}
    launch = {e["agent_id"]: e for e in evs if e["event"] == "launch" and e["agent_id"]}
    end = {e["agent_id"]: e for e in evs if e["event"] in ("done", "wip") and e["agent_id"]}
    by = collections.defaultdict(list)
    for aid, e in launch.items():
        by[e["tags"] or "untagged"].append(aid)
    for tag, aids in sorted(by.items()):
        got = [led[a] for a in aids if a in led]
        if not got:
            continue
        mins = [(int(end[a]["ts"]) - int(launch[a]["ts"])) / 60 for a in aids if a in end]
        print(f"{tag:14} n={len(got):3} {sum(int(r['cost_units']) for r in got) / len(got) / 1e6:.2f}M/agent "
              f"{sum(int(r['requests']) for r in got) / len(got):4.0f} calls wip={sum(r['outcome'] == 'wip' for r in got)}/{len(got)}" +
              (f" launch->end median {statistics.median(mins):.0f} min" if mins else ""))
    plan = {e["code"]: int(e["ts"]) for e in evs if e["event"] == "plan"}
    lead = [(int(e["ts"]) - plan[e["code"]]) / 3600 for e in evs if e["event"] == "landed" and e["code"] in plan]
    if lead:
        print(f"plan -> dev: median {statistics.median(lead):.1f} h over {len(lead)} feature(s), max {max(lead):.1f} h")


def cmd_observe(args):
    """The observer's facts in one print, and its journal: `observe` reads, `observe record "<line>"` closes a run."""
    if args[:1] == ["record"] and len(args) == 2 and args[1].strip():
        os.makedirs(limits.STUDIO_HOME, exist_ok=True)
        with open(limits.OBSERVER_LOG, "a", encoding="utf-8") as f:
            f.write(json.dumps({"t": int(time.time()), "note": args[1].strip()}, ensure_ascii=False) + "\n")
        print("[studio] обзор записан")
        return
    if args:
        refuse('studio.py observe [record "<итог обзора>"]')
    day = time.time() - 86400
    rows = lambda p: list(csv.DictReader(open(p, encoding="utf-8"))) if os.path.exists(p) else []
    print("== конвейер"); cmd_digest([])
    print("== расход и сроки по ролям"); cmd_report([])
    print("== темы (попытки на путь сценария)"); cmd_topic([])
    by = {}
    for e in rows(limits.EVENTS):
        if int(e["ts"]) > day and e["event"] != "stop":
            by.setdefault(e["code"], []).append(e["event"])
    print("== события за сутки по коду: " + str(len(by)))
    for code, evs in sorted(by.items(), key=lambda kv: -len(kv[1]))[:25]:
        print(f"  {code}: " + " ".join(f"{k}x{evs.count(k)}" for k in dict.fromkeys(evs)))
    notes = {}
    if os.path.exists(limits.GUARD_LOG):
        for line in open(limits.GUARD_LOG, encoding="utf-8", errors="replace"):
            try:
                g = json.loads(line)
            except ValueError:
                continue
            if g.get("t", 0) > day and g.get("decision") == "block":
                key = re.sub(r"\d+", "N", str(g.get("note") or g.get("cmd") or "?"))[:70]
                notes[key] = notes.get(key, 0) + 1
    print("== отказы стражей за сутки: " + str(sum(notes.values())))
    for k, n in sorted(notes.items(), key=lambda kv: -kv[1])[:12]:
        print(f"  {n:4} {k}")
    spend = rows(f"{limits.STUDIO_HOME}/lead-spend.csv")
    if spend:
        r = spend[-1]
        print(f"== лид: {r['requests']} запросов, {int(r['units']) / 1e6:.2f}M, контекст {r['context']}, пустых пробуждений {r['idle_wakes']}")
    past = [json.loads(l) for l in open(limits.OBSERVER_LOG, encoding="utf-8")] if os.path.exists(limits.OBSERVER_LOG) else []
    print("== прошлые обзоры (проверь, сработали ли поправки)")
    for p in past[-5:]:
        print(f"  {time.strftime('%m-%d %H:%M', time.localtime(p['t']))} {p['note'][:300]}")


def cmd_migrate(args):
    dry = "--dry-run" in args
    home = os.path.expanduser("~/.claude")
    moves = [(f"{home}/process-events.csv", limits.EVENTS), (f"{home}/agent-spend-ledger.csv", limits.LEDGER),
             (f"{home}/agent-guard/log.jsonl", limits.GUARD_LOG)]
    moves += [(p, f"{limits.STUDIO_HOME}/{os.path.basename(p)}") for p in glob.glob(f"{home}/tools/auto_compact.*")]
    moves += [(f"{home}/lead-spend.csv", f"{limits.STUDIO_HOME}/lead-spend.csv"),
              (f"{home}/lead-watch", f"{limits.STUDIO_HOME}/lead-watch")]
    drops = ([f"{home}/tools/accept.sh", f"{home}/tools/ledger.py", f"{home}/tools/process_event.py", f"{home}/night_mode"] +
             glob.glob(f"{home}/board_guard_state.json.*.tmp") +
             glob.glob(f"{limits.STUDIO_HOME}/*.json.*.tmp"))  # audit 12-08: orphans of interrupted atomic writes
    done = []
    os.makedirs(limits.STUDIO_HOME, exist_ok=True)
    old_board = f"{home}/board_guard_state.json"
    if os.path.exists(old_board) and not os.path.exists(limits.BOARD_STATE):
        done.append(f"board mirror {old_board} -> {limits.BOARD_STATE} (pages, writes, board, board_t)")
        if not dry:
            old = json.load(open(old_board, encoding="utf-8"))
            with open(limits.BOARD_STATE, "w", encoding="utf-8") as f:
                json.dump({k: old.get(k, {} if k != "board_t" else 0) for k in ("pages", "writes", "board", "board_t")}, f)
        drops.append(old_board)
    for src, dst in moves:
        if os.path.exists(src) and not os.path.exists(dst):
            done.append(f"move {src} -> {dst}")
            if not dry:
                shutil.move(src, dst)
    stall = f"{home}/stall"
    if os.path.isdir(stall):
        done.append(f"stall counters {stall} -> pipeline.json")
        if not dry:
            with P.locked() as s:
                for name in os.listdir(stall):
                    if not name.endswith(".head"):
                        try:
                            n = int(open(os.path.join(stall, name)).read().strip() or 0)
                        except (OSError, ValueError):
                            n = 0
                        if n:
                            s.setdefault("stalls", {})[name] = {"head": "", "n": n}
            shutil.rmtree(stall, ignore_errors=True)
    for path in drops + [f"{home}/agent-guard"]:
        if os.path.exists(path):
            done.append(f"delete {path}")
            if not dry:
                shutil.rmtree(path, ignore_errors=True) if os.path.isdir(path) else os.remove(path)
    print("[studio] migrate" + (" (dry-run)" if dry else "") + ":\n  " + ("\n  ".join(done) or "нечего переносить"))


def cmd_digest(_args):
    s = P.load()
    lines = [P.digest(s)]
    try:  # owner 12-16: the lead's own initiative - every wait goes to the top open pain
        with open(os.path.join(os.path.dirname(HERE), "PAINS.md"), encoding="utf-8") as f:
            pains = [l[6:].strip() for l in f if l.startswith("- [ ] ")]
        if pains:
            lines.append(f"  боли лида: открыто {len(pains)} (.claude/PAINS.md); пока что-то ждёт — делай №1:")
            lines += [f"    {i}. {p[:180]}" for i, p in enumerate(pains[:3], 1)]
    except OSError:
        lines.append("  .claude/PAINS.md не читается — список болей лида пропал")
    try:
        board =json.load(open(limits.BOARD_STATE, encoding="utf-8")).get("board", {})
        by = {}
        for row in board.values():
            if row.get("status") in ("В работе", "Готово к старту", "На проверке", "Заблокировано"):
                by[row["status"]] = by.get(row["status"], 0) + 1
        if by:
            lines.append("  доска (зеркало): " + "; ".join(f"{k} {v}" for k, v in sorted(by.items())) +
                         " — разбор хвостов одной пачкой через board, запуск они не держат")
    except (OSError, ValueError):
        lines.append("  зеркала доски нет: первый запуск board в сессии — TAILS-запрос (.claude/agents/board.md)")
    ready = P.next_work(s)
    if ready:
        lines.append("  к запуску: " + " ".join(ready[:8]))
    lines.append("  процедура лида (цель, дизайн, пакеты, сборка, посадка, долгая полировка): вызови навык desert-engine-lead")
    print("\n".join(lines))


COMMANDS = {"digest": cmd_digest, "plan": cmd_plan, "launch": cmd_launch, "accept": cmd_accept, "merge": cmd_merge,
            "built": cmd_built, "passed": cmd_passed, "landed": cmd_landed, "drop": cmd_drop, "board": cmd_board,
            "ratchet": cmd_ratchet, "failed": cmd_failed, "topic": cmd_topic,
            "night": cmd_night, "wait": cmd_wait, "report": cmd_report, "observe": cmd_observe, "migrate": cmd_migrate}

if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in COMMANDS:
        print(__doc__)
        sys.exit(2)
    COMMANDS[sys.argv[1]](sys.argv[2:])
