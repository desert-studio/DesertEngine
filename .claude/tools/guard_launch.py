#!/usr/bin/env python3
"""guard_launch — the lead's launch rules (agent_guard's dispatcher calls `lead_launch_refusal`).

Code in the prompt, ceiling of live agents, disk, no sonnet, model and effort of an architect, no duplicate live run,
stall, stale branch, unbuilt runs, topic tries and the unlanded ratchet (pipeline.py), brief of a fix (size, red
scenario, architecture), the instrument before a defect fix or a defect design, engineer only for a PLANNED package.
"""
import json
import os
import re
import shutil
import subprocess
import time

import limits
import pipeline as P

READ_ONLY_AGENTS = ("explore", "plan", "board", "architect", "reviewer", "acceptance", "observer")  # no code edits: no work brief needed
CODE_RE = r"[A-Z][A-Z0-9]*(?:-[A-Z0-9+]+)*"
ARCH_KEYS = ("Эталон", "Варианты", "Выбор")
BRIEF_PATH = re.compile(r"(?:[A-Za-z]:)?/[^\s'\";|&]*BRIEF[A-Za-z0-9_-]*\.md")
INSTRUMENT = re.compile(r"^\s*Прибор:\s*`?([^`\s]+)`?", re.M)
FEATURE_LINE = re.compile(r"^\s*Фича:\s*(\S[^\n]*?)\s*$", re.M)
CAUSE_LINE = re.compile(r"^\s*Причина:[^\n]*?([\w/.-]+\.(?:cpp|hpp|h|mm|glslh|shader|py|lua|scn):\d+|"
                        r"\b(?:проход|pass|ресурс|resource|поток|thread|блокировк|lock)\w*\s+[«\"'`][^»\"'`\n]+[»\"'`])",
                        re.M | re.I)
CAUSE_HEDGE = re.compile(r"^\s*Причина:[^\n]*\b(unknown|unmeasured|likely|candidates?|not yet|возможно|вероятно|кандидат\w*)",
                         re.M | re.I)
KIND_LINE = re.compile(r"^\s*Дефект:\s*(\S+)", re.M)
# what the defect IS (its goal and the picture it must show); a «Замер» or «Порог» line reports every metric of a run, the
# flicker gate that guards a blur fix among them (12-15 SMEAR-HUNT)
FLICKER = re.compile(r"^\s*(?:Тогда|Цель)[^\n]*(flicker|sparkle|shimmer|ghost|popping|мерцан|мига|искр|рябь|"
                     r"дрож(?!ь камеры))", re.M | re.I)
PASSDIFF_HEAD = re.compile(r"^# passdiff capture=(\S.*?) frames=(\d+),(\d+) region=")
NOT_INSTRUMENT = re.compile(r"\.(png|jpe?g|bmp|exr|mp4|webm|gif|scn|py|md)$", re.I)
GOALS_MD = os.path.join(limits.REPO, ".claude", "GOALS.md")  # the self-check points it at its own file


def code_of(prompt):
    m = re.search(r"You are agent (" + CODE_RE + r")", prompt or "")
    return m.group(1) if m else None


def base_code(code):
    return re.sub(r"(-(REV|FIX)\d*)?(-\d+)?$", "", code or "")


def stale_branch_refusal(code, prompt):
    """Owner 10-29: no new step on a branch whose oldest commit not in dev is older than limits.STALE_BRANCH_H."""
    if "ПОСАДКА:" in prompt:
        return None
    for br in (f"origin/task/{code}", f"origin/task/{base_code(code)}"):
        rc, out = P.git(limits.LAND_TREE, "log", "--format=%ct", "--reverse", f"{limits.TRUNK}..{br}")
        if rc == 0 and out:
            age = (time.time() - int(out.split()[0])) / 3600
            if age > limits.STALE_BRANCH_H:
                return (f"{br} не в dev уже {age:.0f} ч: новый шаг в невлитую ветку запрещён. Сначала влей её; работа на "
                        "посадку (слияние, ошибки компиляции) — с «ПОСАДКА: <что>» в промпте.")
            return None
    return None


def unbuilt_refusal(s, code):
    """Owner 11-25: one code run and one review-fix run may precede the build; the third waits for it."""
    since = 0
    try:
        with open(limits.BUILD_LEDGER, encoding="utf-8") as f:
            since = max((json.loads(line).get("t", 0) for line in f if line.strip()), default=0)
    except (OSError, ValueError):
        pass
    runs = [r for r in s["runs"].values() if r.get("t1", 0) > since and base_code(r.get("code")) == base_code(code)
            and r.get("type") not in READ_ONLY_AGENTS and r.get("outcome") != "refused"]  # a refusal left no code to build
    if len(runs) < limits.RUNS_BEFORE_BUILD:
        return None
    return (f"{base_code(code)}: сдано {len(runs)} захода после последней сборки (limits.RUNS_BEFORE_BUILD) — следующий только "
            "после сборки пачки: studio.py merge, build_land.sh.")


HUNT_LINE = re.compile(r"^Охота:\s*\S", re.M)


def hunt_brief_refusal(path, text):
    """A knockout hunt (line «Охота: <question>») commits nothing: it flips one knob per run, measures and reverts.
    The fix-brief form (Архитектура, a red run, Тогда [frame]) does not fit it - 12-16 one hunt brief took 4 refusals.
    It needs only what it does and the scenario it measures with (an existing .scn and its threshold line)."""
    if P.section(text, "Сделать") is None:
        return f"бриф охоты {path}: нет «## Сделать» (ручки по одной на прогон, замер, откат)."
    scen = P.section(text, "Сценарий") or ""
    scn = re.search(r"[\w:./\\-]+\.scn\b", scen)
    if not scn or not os.path.exists(scn.group(0)):
        return f"бриф охоты {path}: в «## Сценарий» нет существующего .scn, которым мерить."
    if not re.search(r"^\s*(Порог|Тогда)\b", scen, re.M):
        return f"бриф охоты {path}: в «## Сценарий» нет строки «Порог …» (число, по которому ручка виновна)."
    return None


def fix_brief_refusal(path, text):
    body = P.section(text, "Сделать")
    if body is None:
        return f"в брифе {path} нет раздела «## Сделать»."
    scen = P.section(text, "Сценарий")
    if not scen or not re.search(r"^\s*(Тогда|Then)[^\n]*\[[\w.-]+\]", scen, re.M):
        return f"в брифе {path} нет «## Сценарий» со строкой «Тогда [имя_кадра]: что видно» (спека = сценарий до кода)."
    red = P.red_errors(text)
    if red:
        return f"бриф {path}: " + "; ".join(red[:3])
    arch = P.section(text, "Архитектура")
    missing = [k for k in ARCH_KEYS if not arch or not re.search(rf"^\s*[-*]?\s*{k}:\s*\S", arch, re.M)]
    if missing:
        return (f"в брифе {path} нет «## Архитектура» со строками {', '.join(k + ':' for k in ARCH_KEYS)} (не хватает: "
                f"{', '.join(missing)}): какой паттерн C++ взят за эталон, какие варианты отброшены, почему этот.")
    items, (max_items, max_chars) = re.findall(r"^\s*\d+[.)]\s", body, re.M), limits.FIX_BRIEF
    if len(items) > max_items or len(body) > max_chars:
        return (f"задача крупнее починки — «## Сделать» {len(items)} пунктов / {len(body)} знаков (limits.FIX_BRIEF = "
                f"{max_items} / {max_chars}). Это фича: architect → studio.py plan → engineer на пакет.")
    return None


def remainder_commits(tree):
    try:
        r = subprocess.run(["git", "-C", tree, "log", "--format=%h", "origin/dev..HEAD", "--", "REMAINDER.md"],
                           capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return 0
    return len(r.stdout.split()) if r.returncode == 0 else 0


def package_spend_refusal(code, brief, pkg):
    """Lead 11-27: a package that left two remainders is split, not rerun (its size: pipeline.size_errors)."""
    tree = pkg.get("tree") or ""
    remainder = os.path.join(tree, "REMAINDER.md")
    if os.path.isfile(remainder) and os.path.getmtime(brief) < os.path.getmtime(remainder) and remainder_commits(tree) >= 2:
        return (f"пакет {code} уже дважды оставил REMAINDER.md с тем же брифом — третий заход тем же путём не запускать: "
                "раздели остаток на новые брифы поменьше (studio.py plan).")
    return None


def build_running():
    """The log of a build the ledger started, still being written (build_gate.state_of)."""
    import build_gate
    return next((r.get("log") for r in build_gate.ledger()[-6:] if build_gate.state_of(r) == "running"), None)


def feature_brief_refusal(path, text, code, s):
    """An engineer runs ONE planned package of a design that is a parallel plan over disjoint files."""
    design = re.search(r"^## Дизайн[^\n]*\n\s*(\S+\.md)", text, re.M)
    if not design or not os.path.isfile(design.group(1)):
        return f"бриф {path} для engineer без «## Дизайн» с путём к файлу дизайна (агент architect)."
    errs = P.design_errors(design.group(1))
    if errs:
        return f"дизайн {design.group(1)} не годится к запуску: " + "; ".join(errs[:3])
    named = re.search(r"^Код:\s*(" + CODE_RE + r")\s*$", P.section(text, "Пакет") or "", re.M)
    if not named or named.group(1) != code:
        return (f"бриф {path}: в «## Пакет» нет строки «Код: {code}» — engineer запускается только на пакет, а бриф пакета "
                "пишет `python .claude/tools/studio.py plan <КОД> <дизайн.md>` (он же создаёт дерево и коммит контракта).")
    feat, letter = P.split_code(s, code)
    if not letter:
        return f"пакет {code} не спланирован: python .claude/tools/studio.py plan <КОД> <дизайн.md>, запуск — по его строкам."
    clash = P.overlap_refusal(s, feat, letter)
    if clash:
        return clash
    pkg = ((s.get("features") or {}).get(feat) or {}).get("packages", {}).get(letter) or {}
    spend = package_spend_refusal(code, path, pkg)
    if spend:
        return spend
    body = P.section(text, "Сделать") or ""
    items, (max_items, max_chars) = re.findall(r"^\s*\d+[.)]\s", body, re.M), limits.FEATURE_BRIEF
    if len(items) > max_items or len(body) > max_chars:
        return f"«## Сделать» {len(items)} пунктов / {len(body)} знаков (limits.FEATURE_BRIEF) — подробности живут в дизайне."
    return None


def free_gb():
    root = limits.WORKTREE_ROOT if os.path.isdir(limits.WORKTREE_ROOT) else os.path.splitdrive(limits.WORKTREE_ROOT)[0] + "/"
    try:
        return shutil.disk_usage(root or "/").free / 1024 ** 3
    except OSError:
        return float(limits.MIN_FREE_DISK_GB)


# A process feature (the wrapper, the queue, the panel) is measured on the tool it changes, not a frame: its «Сцена:»
# names that program (.py/.sh) - 12-16 a landing-queue architect took 2 refusals for a .scn it does not need.
GOAL_LINES = (("Цель:", r"Цель:\s*\S"), ("Сцена:", r"Сцена:[^\n]*\.(scn|py|sh)\b"), ("Число:", r"Число:[^\n]*\d"),
              ("Не входит:", r"Не входит:\s*\S"))


def goal_refusal(prompt):
    """Owner 12-01: no design without a measurable goal; a vague task is asked back, not guessed (audit П1)."""
    missing = [name for name, rx in GOAL_LINES if not re.search(rx, prompt)]
    if not missing:
        return None
    return ("архитектор без цели: в промпте нет " + ", ".join(missing) + ". Блок «Цель:» (что видно), «Сцена:» (.scn и "
            "проход камеры), «Число:» (метрика и порог), «Не входит:». Число и сцену лид ставит сам (замер, эталон); "
            "владельца спрашивают только о том, что видит игрок и не выводится из замера.")


GATED_AGENTS = ("fixer", "engineer", "architect")  # launches that open a try on a subject


def unlanded_refusal(prompt):
    """G5: the count of unlanded branches is a ratchet. The self-check replaces this name, so it never reads git."""
    return P.unlanded_refusal(prompt)


def gate_refusal(s, prompt, text=""):
    """G2 + G5: tries are counted per scenario path (a renamed code is the same subject); land or drop first.
    The subject is the scenario the prompt names, else the one its brief names."""
    scn = P.scenario_of(prompt) or P.scenario_of(text)
    why = P.topic_refusal(s, scn, prompt + "\n" + text if text else prompt) if scn else None
    return why or unlanded_refusal(prompt)


def root_gate(s, tin, kind, prompt, text=""):
    """Lead 12-04: after limits.ROOT_AFTER_LANDINGS landings on one subject, the root, not the next residue."""
    scn = P.scenario_of(prompt) or P.scenario_of(text)
    return P.root_refusal(s, scn, kind, str(tin.get("model") or ""), str(tin.get("effort") or ""), prompt + "\n" + text)


def lead_launch_refusal(tin, s, disk_gb=None):
    kind = (tin.get("subagent_type") or "general-purpose").lower()
    prompt = str(tin.get("prompt") or "")
    if "sonnet" in str(tin.get("model") or "").lower():
        return "sonnet не запускать (владелец 09-29: на задачу он дороже основной модели). Разведка — haiku Explore."
    if kind == "architect" and not any(m in str(tin.get("model") or "").lower() for m in ("fable", "opus")):
        return ('архитектор: модель выбирает лид явно (владелец 12-07) — model: "opus" для узкой причины, '
                'дизайна по известной причине, ассетов; model: "fable" только для открытой причины вида/рендера '
                'после неудачных попыток или большой переписки.')
    if str(tin.get("effort") or "").lower() in ("xhigh", "max") and not P.ROOT_LINE.search(prompt):
        return ("effort xhigh/max — только поиск исходной причины (строка «Корень:», владелец 12-04): аудит, дизайн, "
                "починка идут на обычном уровне; глубже проверяется лишь то, что они не доказали.")
    if kind in P.NOT_COUNTED:
        return None
    if kind == "reviewer":
        return ("лид reviewer не запускает (владелец 11-27: двойное ревью запрещено). Ревью одно — его зовёт сам engineer/fixer "
                "в «## Цепочке» брифа; лид читает итог в отчёте автора.")
    if kind == "acceptance":
        runs = set(re.findall(r"[\w./-]+\.scn\b", prompt))
        repeats = re.findall(r"(?:\bx\s*\d|\b\d+\s*x\b|×\s*\d|\btwice\b|дважд)", prompt, re.I)
        if len(runs) > limits.ACCEPTANCE_RUNS or repeats:
            return (f"одна приёмка = limits.ACCEPTANCE_RUNS ({limits.ACCEPTANCE_RUNS}) прогон сценария (два прогона в одном "
                    "агенте = 88-95k контекста кадров). Второй прогон или сценарий — свежий агент acceptance; отчёт таблицей.")
    code = code_of(prompt)
    if code and kind == "general-purpose":
        return ("одна правка идёт агентом fixer (SPEND-TOTAL-5X: у general-purpose полный набор инструментов, +22k на каждый запрос) — "
                'Agent(subagent_type: "fixer", …).')
    if not code:
        return "в промпте нет кода: первая строка «You are agent <КОД>» (для пакета фичи — <КОД>-<A..D>)."
    if kind == "architect":
        why = goal_refusal(prompt)
        if why:
            return why
    gb = free_gb() if disk_gb is None else disk_gb
    if gb < limits.MIN_FREE_DISK_GB:
        return (f"на диске деревьев ({limits.WORKTREE_ROOT}) свободно {gb:.1f} ГБ < limits.MIN_FREE_DISK_GB "
                f"({limits.MIN_FREE_DISK_GB}). Сначала studio.py landed для севших фич.")
    building = build_running()
    if building and kind == "acceptance":
        return f"идёт сборка ({building}): сборка идёт одна на машине, без агентов (build_gate). Дождись её .rc."
    live = P.live_runs(s)
    cap = limits.NIGHT_MAX_AGENTS if P.night(s) else limits.MAX_AGENTS
    if len(live) >= cap:
        return (f"живых агентов {len(live)} — потолок владельца {cap}{' (ночной режим)' if P.night(s) else ''}: "
                f"{', '.join(sorted(r['code'] for r in live.values()))}. Дождись сдачи.")
    twin = [a for a, r in live.items() if r["code"] == code]
    if twin:
        return f"заход {code} ещё идёт ({twin[0]}): второй агент с тем же кодом правит то же дерево. Параллельная работа — другой пакет."
    if kind == "architect":
        why = gate_refusal(s, prompt) or root_gate(s, tin, kind, prompt) or instrument_refusal(kind, prompt)
        if why:
            return why
    if kind in READ_ONLY_AGENTS:
        return None
    # Owner 12-08: an independent process audit (code AUDIT-*) writes only its report; no work brief, no try.
    if code.startswith("AUDIT-") and kind == "claude":
        return None
    if tin.get("isolation"):
        return "isolation не задаётся: дерево пакета создаёт studio.py plan (от коммита контракта, на диске limits.WORKTREE_ROOT)."
    found = BRIEF_PATH.search(prompt)
    if not found:
        return "рабочий агент запускается только по файлу брифа (…BRIEF*.md в промпте)."
    try:
        text = open(found.group(0), encoding="utf-8").read()
    except OSError:
        return f"бриф {found.group(0)} не читается."
    if HUNT_LINE.search(text) and kind not in ("engineer", "fixer"):
        return hunt_brief_refusal(found.group(0), text)
    stall = (s.get("stalls") or {}).get(code, {}).get("n", 0)
    if stall >= limits.STALL_PASSES and "## Пересмотр" not in text:
        return (f"{code}: {stall} сдачи без продвижения — тем же путём не запускать: впиши в бриф «## Пересмотр» "
                "(причина застоя и новый подход).")
    if kind in GATED_AGENTS:
        why = (gate_refusal(s, prompt, text) or root_gate(s, tin, kind, prompt, text) or
               (instrument_refusal(kind, prompt, text) if kind == "fixer" or KIND_LINE.search(text) else None))
        if why:
            return why
    why = feature_brief_refusal(found.group(0), text, code, s) if kind == "engineer" else fix_brief_refusal(found.group(0), text)
    return why or unbuilt_refusal(s, code) or stale_branch_refusal(code, prompt)


def kind_refusal(path, both):
    """AUDIT-3 #1: the brief names its defect kind and the instrument is an artifact of that kind (limits.DEFECT_KINDS).
    A temporal defect (flicker, sparkle, ghosting, popping) is answered only by a headed passdiff of two frames."""
    m = KIND_LINE.search(both)
    kinds = "|".join(limits.DEFECT_KINDS)
    if not m or m.group(1).lower() not in limits.DEFECT_KINDS:
        return (f"бриф дефекта без строки «Дефект: <{kinds}>» — по виду выбирается прибор (limits.DEFECT_KINDS, "
                "навык desert-engine-debuggers).")
    kind = m.group(1).lower()
    p = path.replace("\\", "/")
    flick = FLICKER.search(both)
    if flick and kind not in ("время", "пиксель"):
        return (f"«{flick.group(1)}» в цели/приёмке, а вид «{kind}»: мерцание, искры, ghosting и popping — вид «время», "
                "прибор — `ngfx-capture -n 2`, затем `.claude/tools/ngfx.py passdiff ... --region ... --out passdiff-*.txt`.")
    if not re.search(limits.DEFECT_KINDS[kind], p, re.I):
        return (f"«Прибор: {path}» не прибор вида «{kind}»: нужен файл по шаблону {limits.DEFECT_KINDS[kind]} "
                "(limits.DEFECT_KINDS).")
    if kind == "время" or p.lower().endswith(".txt") and "passdiff" in p.lower():
        try:
            head = open(path, encoding="utf-8", errors="replace").readline()
        except OSError:
            head = ""
        h = PASSDIFF_HEAD.match(head)
        if not h:
            return (f"«Прибор: {path}» — passdiff без шапки «# passdiff capture=...»: сними его заново с `--out` "
                    "(.claude/tools/ngfx.py).")
        if h.group(2) == h.group(3) or not os.path.exists(h.group(1)):
            return f"«Прибор: {path}» — шапка passdiff называет один кадр или несуществующий захват {h.group(1)}."
    return None


def instrument_refusal(kind, prompt, text=""):
    """Audit 12-08 (section 4.1): the instrument comes BEFORE the first fixer or defect architect, not after failures.
    A fixer brief names an instrument artifact (`Прибор: <path>`: capture, pass dump, hang stacks, minidump, GPU trace,
    validation log, build log) and the cause it shows (`Причина:` file:line or pass/resource/thread). An architect runs
    on an instrument artifact too, or on a feature of GOALS.md (`Фича: <heading>`). A frame, a scenario, a brief or a
    design is not an instrument. Landing work («ПОСАДКА:») is exempt."""
    if "ПОСАДКА:" in prompt:
        return None
    both = prompt + "\n" + text
    found = INSTRUMENT.search(both)
    if found:
        path = found.group(1).strip("\"'")
        if not os.path.exists(path):
            return f"«Прибор: {path}» — такого файла нет. Сначала сними прибор (навык desert-engine-debuggers), путь — в бриф."
        if os.path.isdir(path):
            return f"«Прибор: {path}» — это каталог; прибор — один файл-артефакт (навык desert-engine-debuggers)."
        if NOT_INSTRUMENT.search(path):
            return (f"«Прибор: {path}» — это кадр, сценарий, скрипт или записка, не прибор: по кадру причина угадывается "
                    "(аудит Н1). Таблица «вид дефекта → прибор» — limits.DEFECT_KINDS и навык desert-engine-debuggers.")
        why = kind_refusal(path, both)
        if why:
            return why
    if kind == "fixer":
        if not found:
            return ("бриф починки без «Прибор: <путь к артефакту>» — прибор до первой попытки, не после неудач (аудит 12-08, "
                    "раздел 4): таблица в навыке desert-engine-debuggers. Новая фича — architect со строкой «Фича:».")
        if CAUSE_HEDGE.search(both):
            return ("«Причина:» — список подозреваемых или «не измерено», а не причина. Fixer берёт одну названную причину; "
                    "неизвестная — охота (architect с «Корень:», навык desert-engine-lead).")
        if not CAUSE_LINE.search(both):
            return ("fixer принимает только названную причину: «Причина: <файл:строка>» или проход/ресурс/поток с именем "
                    "в кавычках из прибора. "
                    "Причины нет — это охота: прибор, потом бриф.")
        return None
    if kind in ("architect", "engineer") and not found and KIND_LINE.search(both):
        return ("«Дефект:» без «Прибор: <путь>» — у дефекта сначала прибор его вида (limits.DEFECT_KINDS); «Фича:» "
                "дефект не освобождает.")
    if kind == "architect" and not found:
        named = FEATURE_LINE.search(both)
        try:
            heads = [l[3:].strip().lower() for l in open(GOALS_MD, encoding="utf-8") if l.startswith("## ")]
        except OSError:
            heads = []
        if named and any(named.group(1).strip().lower() in h for h in heads):
            return None
        return ("architect: в промпте нет «Прибор: <путь>» (дефект) или «Фича: <заголовок .claude/GOALS.md>» (новая "
                "фича). Дефект без прибора проектировать нельзя — сначала прибор (навык desert-engine-debuggers).")
    return None
