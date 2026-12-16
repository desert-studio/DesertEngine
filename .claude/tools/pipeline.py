#!/usr/bin/env python3
"""pipeline — the feature pipeline's state and the rules read from a design file. One owner for each:

  * the design format («## Порядок» = «### Контракт» + 1..MAX_PACKAGES «### Пакет A..» with a «Файлы:» and a
    «Закрывает:» line; every numbered difference of «## Отличия» is closed by exactly one package; «## Приёмка»
    names the .scn file and one package owns it):
    parse_design / design_errors — used by the architect's hand-in check, `studio.py plan` and the engineer launch;
  * file ownership: owner_of / overlap / violations — used at launch, on every Edit/Write and at accept/merge;
  * who runs now: the run registry (register_launch / mark_stopped / live_runs), written only by agent_guard;
  * what is in flight: features and their stage, written only by studio.py;
  * the gates of a complaint (PROCESS-GATES): red_errors (a red scenario before code), size_errors (a package fits
    one run), topic_refusal / topic_record (tries per scenario path), unlanded_refusal (the unlanded-branch ratchet),
    ratchet_count (the suite of `Порог` steps only grows) — called by studio.py and agent_guard.

State: limits.PIPELINE (JSON), changed only inside `with locked() as s:`.
  {"v": 1, "night_until": epoch,
   "features": {CODE: {"stage": design|code|review|build|accept|land|done|dropped, "t": epoch, "design": path,
                       "base": sha, "contract": [path], "branch": "task/CODE", "note": str,
                       "packages": {"A": {"name": str, "files": [pattern], "tree": dir, "branch": "task/CODE-A",
                                          "brief": path, "state": planned|running|handed|accepted, "head": sha,
                                          "stall": n, "strays": [path]}}}},
   "runs": {agent_id: {"code": str, "type": str, "t0": epoch, "t1": epoch|0, "accepted": epoch|0, "outcome": str}},
   "stalls": {code: {"head": sha, "n": hand-ins without a new commit}},
   "topics": {"Scenarios/….scn": {"tries": failed tries, "causes": [str], "open": [CODE in flight],
                                  "log": [{"code", "outcome": open|failed|dropped|landed|seed, "cause", "t"}]}},
   "board_queue": [{"code": str, "status": str, "line": str, "t": epoch, "sent": epoch|0}]}
Events: limits.EVENTS (CSV: ts, event, code, agent_id, tags), appended only by event().
"""
import contextlib
import csv
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys
import time

import limits

DESIGN_KEYS = ("Эталон", "Отличия", "Вопросы", "Архитектура", "Порядок", "Приёмка")
STAGES = ("design", "code", "review", "build", "accept", "land", "done", "dropped")
NEXT = {"design": "studio.py plan {c} <design.md>",
        "code": "запусти пакеты (studio.py launch {c}); на сдачу — studio.py accept {c}-<ПАКЕТ>",
        "review": "reviewer на каждый пакет параллельно; затем studio.py merge {c}",
        "build": "bash .claude/tools/build_land.sh <дерево> <лог>; затем studio.py built ok|fail",
        "accept": "агент acceptance по Scenarios; затем studio.py passed {c}",
        "land": "scripts/Dev/land_dev.sh; затем studio.py landed {c}"}
NOT_COUNTED = ("explore", "board", "observer")  # observer: owner 12-01, one process watcher beside the slots
WRITERS = ("engineer", "fixer", "general-purpose")  # their hand-in is accepted by `studio.py accept`

_PKG = re.compile(r"^### Пакет ([A-Z])\b[ \t]*(?:[—:–-][ \t]*)?([^\n]*)\n(.*?)(?=^### |^## |\Z)", re.S | re.M)
_CONTRACT = re.compile(r"^### Контракт[^\n]*\n(.*?)(?=^### |^## |\Z)", re.S | re.M)
_FILES = re.compile(r"^\s*Файлы:\s*(.+)$", re.M)
_CLOSES = re.compile(r"^\s*Закрывает:\s*(.+)$", re.M)
_READS = re.compile(r"^\s*Читает:\s*(.+)$", re.M)
_ID_RANGE = re.compile(r"([A-ZА-ЯЁ]{1,3})(\d{1,3})(?:\s*[-–—]\s*(?:[A-ZА-ЯЁ]{1,3})?(\d{1,3}))?")
_DIFF = re.compile(r"^\s*(?:[-*]\s+|\|\s*|#{3,4}\s+)?\*{0,2}([A-ZА-ЯЁ]{1,3}\d{1,3})\b[^\n]*$", re.M)
_SCN = re.compile(r"Scenarios/[\w./-]+\.scn")
_FRAME = re.compile(r"\[([\w.-]+)\]")
# A network scenario names the role first («Тогда A net_bytes …»), so both leading words may be the frame.
_SCN_STEP = re.compile(r"^\s*(?:Тогда(?:-вид)?|Then(?:-view)?)\s+(\S+)(?:\s+(\S+))?", re.M)
UNPROVEN = "НЕ ДОКАЗАНО"
_HERE = os.path.dirname(os.path.abspath(__file__))
UNLANDED_BASELINE = os.path.join(os.path.dirname(_HERE), "unlanded_baseline")
TOPIC_OUTCOMES = ("open", "failed", "dropped", "landed")
_THRESHOLD = re.compile(r"^\s*(?:[-*]\s*)?\*{0,2}Порог\*{0,2}\s*\[[\w.-]+\]\s*:\s*\S", re.M)  # design / fix brief
_SCN_THRESHOLD = re.compile(r"^[ \t]*Порог[ \t]+\S+[ \t]+\S+[ \t]+\S+[ \t]+\S+", re.M)       # scenario step
_RED = re.compile(r"^\s*(?:[-*]\s*)?\*{0,2}Красный:\*{0,2}\s*`?([^`\s]+)`?", re.M)
_PROBE = re.compile(r"^\s*(?:[-*]\s*)?\*{0,2}Замер:\*{0,2}[^\n]*\.scn\b", re.M)
_NOISE = re.compile(r"^\s*(?:[-*]\s*)?\*{0,2}Шум:\*{0,2}[ 	]*(\d+(?:\.\d+)?)\s*<\s*(?:порог\s*)?(\d+(?:\.\d+)?)", re.M)
_CAUSE = re.compile(r"^\s*(?:[-*]\s*)?\*{0,2}Причина:\*{0,2}[ \t]*(\S[^\n]*)$", re.M)
_BAR = re.compile(r"[^\s`'\"«»()]*BAR\.md")
_STEP = re.compile(r"^\s*\d+[.)]\s", re.M)
TOOLING = (".claude/", "scripts/", "CLAUDE.md")  # a design over these only has no editor scenario
_PATH = re.compile(r"[A-Za-z0-9_.][A-Za-z0-9_./*\[\]?+-]*")
_THEN = re.compile(r"^\s*(?:[-*]\s*)?(?:Тогда|Then)[^\n]*\[[\w.-]+\][^\n]*$", re.M)
# A plan that is a queue, not a parallel split (owner 11-26: «не растягивать задачу на 1000 лет»).
SERIAL = [re.compile(p, re.I) for p in (
    r"\b(?:[2-9]|\d{2,})\s*(?:дн[яей]\w*|days)\b", r"\b(?:день|day)\s*[2-9]\b", r"следующ\w+\s+(?:день|дня|заход\w*)",
    r"\b(?:после)?завтра\b|\btomorrow\b", r"\bнедел\w*|\bweeks?\b", r"заход\w*\s+\d+\s*(?:из|/)\s*\d+",
    r"(?:после|after)\s+(?:пакета|package)\s+[A-Z]\b", r"пакет\s+[A-Z]\s+(?:жд[её]т|после)\b",
    r"заход\w*\s+(?:идут\s+)?(?:строго\s+)?последовательн|последовательн\w+\s+заход|\bserial runs?\b")]


def section(text, name):
    m = re.search(rf"^## {name}[^\n]*\n(.*?)(?=^## |\Z)", text, re.S | re.M)
    return m.group(1) if m else None


def parse_reads(body):
    """«Читает: path:a-b;c-d, path2:e-f» - the line ranges an engineer reads of an owned file too long to read whole."""
    m, reads = _READS.search(body), {}
    for entry in (m.group(1).split(",") if m else []):
        path, _, spans = entry.strip().strip("`").rpartition(":")
        got = [[int(a), int(b)] for a, b in re.findall(r"(\d+)-(\d+)", spans)]
        if path and got:
            reads.setdefault(norm_pat(path), []).extend(got)
    return reads


def norm_pat(p):
    p = p.strip().strip("`'\" ").replace("\\", "/")
    p = p[2:] if p.startswith("./") else p
    return p[:-2] if p.endswith("/**") else p


def _wild(p):
    return p.endswith("/") or any(c in p for c in "*?[")


def matches(path, pat):
    path, pat = path.replace("\\", "/").lower(), pat.lower()
    return path.startswith(pat) if pat.endswith("/") else fnmatch.fnmatchcase(path, pat)


def overlap(p, q):
    """True when some file can match both patterns (exact file, `Dir/` subtree, or a glob)."""
    if not _wild(p) and not _wild(q):
        return p.lower() == q.lower()
    if not _wild(p):
        return matches(p, q)
    if not _wild(q):
        return matches(q, p)
    lp, lq = re.split(r"[*?\[]", p, 1)[0].lower(), re.split(r"[*?\[]", q, 1)[0].lower()
    if not (lp.startswith(lq) or lq.startswith(lp)):
        return False
    sp = "" if p.endswith("/") else re.split(r"[*?\]]", p)[-1].lower()
    sq = "" if q.endswith("/") else re.split(r"[*?\]]", q)[-1].lower()
    return sp.endswith(sq) or sq.endswith(sp)


def contract_dir(design_path):
    """Where the architect puts the contract headers in full: <design without .md>-contract/<repo-relative path>."""
    return re.sub(r"\.md$", "", design_path.replace("\\", "/")) + "-contract"


def parse_design(path):
    """{"text", "contract": [path], "packages": {letter: {"name", "files": [pattern], "body"}}, "then": [line]}"""
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    order = section(text, "Порядок") or ""
    contract = []
    m = _CONTRACT.search(order)
    if m:
        for line in m.group(1).splitlines():
            line = line.strip()
            if line.startswith(("-", "*")):
                tok = _PATH.search(line.lstrip("-* `"))
                if tok and ("/" in tok.group(0)):
                    contract.append(norm_pat(tok.group(0)))
    packages, twice = {}, []
    for letter, name, body in _PKG.findall(order):
        if letter in packages:
            twice.append(letter)
        fm = _FILES.search(body)
        files = [norm_pat(x) for x in fm.group(1).split(",") if norm_pat(x)] if fm else []
        cm = _CLOSES.search(body)
        packages[letter] = {"name": name.strip(), "files": files, "body": body.strip(),
                            "closes": expand_ids(cm.group(1)) if cm else [], "reads": parse_reads(body)}
    accept = section(text, "Приёмка") or ""
    diffs = {}
    for m in _DIFF.finditer(section(text, "Отличия") or ""):
        diffs.setdefault(m.group(1), UNPROVEN in m.group(0))
    return {"text": text, "order": order, "contract": contract, "packages": packages, "twice": twice,
            "then": [l.strip() for l in _THEN.findall(accept)], "diffs": diffs,
            # a «Замер:» line names the run that measured the numbers (a KO scenario), not one the acceptance plays
            "scenarios": sorted(set(_SCN.findall(chr(10).join(l for l in accept.splitlines()
                                                            if not l.lstrip().startswith("Замер")))))}


def expand_ids(text):
    """«D1, D3-D5, W7–9» -> [D1, D3, D4, D5, W7, W8, W9]."""
    out = []
    for prefix, a, b in _ID_RANGE.findall(text):
        for n in range(int(a), int(b or a) + 1):
            if prefix + str(n) not in out:
                out.append(prefix + str(n))
    return out


def trace_errors(d):
    """Spec Kit `analyze` / OpenSpec `validate`, in our format: no difference without a package, no package without one."""
    errs, pk, diffs = [], d["packages"], d["diffs"]
    if not diffs:
        return ["в «## Отличия» нет нумерованных отличий: каждая строка-отличие начинается с номера (D1, D2 …)"]
    owners = {}
    for letter in sorted(pk):
        if not pk[letter]["closes"]:
            errs.append(f"пакет {letter} без строки «Закрывает: D1, D2 …» — неизвестно, какие отличия он закрывает")
        for i in pk[letter]["closes"]:
            owners.setdefault(i, []).append(letter)
    ghost = [i for i in owners if i not in diffs]
    if ghost:
        errs.append("«Закрывает» называет отличия, которых нет в «## Отличия»: " + ", ".join(ghost[:8]))
    twice = [f"{i} ({'+'.join(l)})" for i, l in owners.items() if len(l) > 1]
    if twice:
        errs.append("отличие закрывают два пакета: " + ", ".join(twice[:8]) + " — у отличия один владелец")
    lost = [i for i, unproven in diffs.items() if i not in owners and not unproven]
    if lost:
        errs.append("отличия без пакета: " + ", ".join(lost[:12]) + " — отличие, оставленное без владельца, не будет "
                    f"сделано (допустимо только с «{UNPROVEN}» и названным опытом)")
    return errs


# Spec Kit `clarify`, ours: a design is planned only when nothing in it is still a guess (GI-TEMPORAL 11-28 went to code
# with «thresholds unmeasured»; REFR3B..3D failed acceptance on budgets nobody measured before the code).
_QUESTION = re.compile(r"^\s*[-*]\s+(.+)$", re.M)
_ANSWERED = re.compile(r"(?:→|->)\s*\S.*\(([^()]*\S[^()]*)\)\s*$")
_OPEN = re.compile(r"NEEDS CLARIFICATION|TBD|unmeasured|not measured|unread|не\s?замер\w*|не\s?измер\w*|"
                   r"не\s?прочит\w*|не\s?проверен\w*|уточнить|\?\?", re.I)
_BEFORE = re.compile(r"^\s*(?:[-*]\s*)?\*{0,2}До:\*{0,2}\s*`?([^`\s]+)`?", re.M)
_FLOOR = re.compile(r"^\s*(?:[-*]\s*)?\*{0,2}Шум:\*{0,2}[^\n\d]*\d", re.M)


def clarify_errors(d):
    """Every question of «## Вопросы» is answered with its source; no guess is left in the plan or the acceptance."""
    errs = []
    for q in _QUESTION.findall(section(d["text"], "Вопросы") or ""):
        if q.strip().lower() in ("нет", "нет.", "none"):
            continue
        if not _ANSWERED.search(q):
            errs.append(f"открытый вопрос: «{q.strip()[:120]}» — ответь «→ ответ (источник: file:line, замер, кадр)» "
                        "до плана; вопрос владельцу не задаётся, решение — вариант эталона")
    for key in ("Архитектура", "Порядок", "Приёмка"):
        for line in (section(d["text"], key) or "").splitlines():
            m = _OPEN.search(line)
            if m:
                errs.append(f"«## {key}» оставляет догадку («{m.group(0)}»: {line.strip()[:100]}) — замерь или прочитай "
                            "до плана, ответ в «## Вопросы»")
    return errs


def tooling(d):
    """A design over the wrapper only: it has no editor scenario, so no frames, floor or threshold."""
    return all(f.startswith(TOOLING) for p in d["packages"].values() for f in p["files"])


def floor_errors(d):
    """A visible design is planned against frames already shot on the current build and their measured noise floor."""
    if tooling(d):
        return []
    accept, errs = section(d["text"], "Приёмка") or "", []
    m = _BEFORE.search(accept)
    if not m:
        errs.append("в «## Приёмка» нет строки «До: <папка кадров>» — сценарий сыгран на текущей сборке до кода")
    else:
        path = m.group(1).rstrip(".,;")
        if not (os.path.isdir(path) or os.path.isdir(os.path.join(limits.LAND_TREE, path))):
            errs.append(f"«До: {path}» — папки кадров нет: сыграй сценарий (play_scenario.py) и назови её")
    if not _FLOOR.search(accept):
        errs.append("в «## Приёмка» нет строки «Шум: <число>» — два прогона, scripts/Dev/frames_triage.py RUN1 RUN2; "
                    "каждый порог мерится от этого шума")
    return errs


def scenario_errors(d):
    """OpenSpec ties a scenario to its requirement; ours is an executable file, so the tie is a path with one owner."""
    pk = d["packages"]
    if all(f.startswith(TOOLING) for p in pk.values() for f in p["files"]):
        return []
    if not d["scenarios"]:
        return ["«## Приёмка» не называет файл сценария Scenarios/<Подсистема>/<КОД>.scn"]
    errs = []
    for scn in d["scenarios"]:
        own = [l for l in sorted(pk) if any(matches(scn, f) for f in pk[l]["files"])]
        if len(own) != 1:
            errs.append(f"сценарий {scn}: владельцев {len(own)} — файл сценария входит в «Файлы:» ровно одного пакета")
    return errs


def scenario_gaps(feat):
    """Frames the design promises («Тогда [кадр]») that the written scenario does not shoot. [] = covered."""
    try:
        d = parse_design(feat.get("design") or "")
    except OSError:
        return [f"дизайн {feat.get('design')} не читается"]
    want = [m.group(1) for line in d["then"] for m in [_FRAME.search(line)] if m]
    if not d["scenarios"] or not want:
        return []
    have, gaps = set(), []
    for scn in d["scenarios"]:
        tree = next((p["tree"] for p in feat["packages"].values()
                     if p["state"] != "dropped" and any(matches(scn, f) for f in p["files"])), limits.LAND_TREE)
        try:
            with open(os.path.join(tree, scn), encoding="utf-8", errors="replace") as f:
                have.update(w for pair in _SCN_STEP.findall(f.read()) for w in pair if w)
        except OSError:
            gaps.append(f"{scn} не написан в дереве {tree or '?'}")
    lost = [w for w in want if w not in have]
    if lost and not gaps:
        gaps.append("нет шагов «Тогда <кадр>» для кадров: " + ", ".join(lost[:8]))
    return gaps


def archive_design(code, feat):
    """OpenSpec `archive`, ours: the landed design and its contract leave the scratch disk. Returns the folder or ''."""
    src = feat.get("design") or ""
    dst = f"{limits.ARCHIVE}/{time.strftime('%Y-%m-%d')}-{code}"
    try:
        os.makedirs(dst, exist_ok=True)
        shutil.copy2(src, dst + "/design.md")
        if os.path.isdir(contract_dir(src)):
            shutil.copytree(contract_dir(src), dst + "/contract", dirs_exist_ok=True)
    except OSError:
        return ""
    feat["design"] = dst + "/design.md"
    return dst


def design_errors(path):
    """Every reason the design may not be planned; [] when it is a parallel plan over disjoint files."""
    if not path or not os.path.isfile(path):
        return [f"файл дизайна {path} не найден"]
    d = parse_design(path)
    errs = []
    lost = [k for k in DESIGN_KEYS if section(d["text"], k) is None]
    if lost:
        return ["нет разделов: " + ", ".join("## " + k for k in lost)]
    pk = d["packages"]
    if not pk:
        errs.append("в «## Порядок» нет ни одного «### Пакет A — имя» со строкой «Файлы: …»")
    if len(pk) > limits.MAX_PACKAGES:
        errs.append(f"пакетов {len(pk)} > limits.MAX_PACKAGES ({limits.MAX_PACKAGES}): раздели фичу на две фичи с общим "
                    "контрактом или укрупни пакеты")
    if d["twice"]:
        errs.append("буква пакета повторяется: " + ", ".join(d["twice"]))
    for letter, p in pk.items():
        if not p["files"]:
            errs.append(f"пакет {letter} без строки «Файлы: …» — владение не задано")
    letters = sorted(pk)
    for i, a in enumerate(letters):
        for b in letters[i + 1:]:
            hit = [(x, y) for x in pk[a]["files"] for y in pk[b]["files"] if overlap(x, y)]
            if hit:
                errs.append(f"пересечение владения файлами: пакеты {a} и {b} оба берут {hit[0][0]} / {hit[0][1]} — "
                            "общий файл уходит в «### Контракт» или целиком одному пакету")
    serial = [m.group(0) for rx in SERIAL for m in [rx.search(d["order"])] if m]
    if serial:
        errs.append("последовательный план на дни («" + "», «".join(serial[:3]) + "»): пакеты идут ПАРАЛЛЕЛЬНО в один "
                    "день, друг от друга зависят только через «### Контракт» (владелец 11-26)")
    cdir = contract_dir(path)
    gone = [c for c in d["contract"] if not os.path.isfile(os.path.join(cdir, c))]
    if gone:
        errs.append(f"заголовки контракта не написаны целиком в {cdir}/: " + ", ".join(gone[:4]))
    if not d["then"]:
        errs.append("в «## Приёмка» нет строки «Тогда [кадр]: что видно»")
    gates = size_errors(d["text"])
    if not tooling(d) and not planned_before_gates(path):
        gates += red_errors(d["text"])
    return errs + trace_errors(d) + scenario_errors(d) + clarify_errors(d) + floor_errors(d) + gates


# ---- gates: red scenario, package size, tries per subject, unlanded ratchet (PROCESS-GATES G1-G6) -------------------
def _in_land(path):
    path = path.rstrip(".,;")
    return path if os.path.exists(path) else os.path.join(limits.LAND_TREE, path)


def gates_since():
    """Epoch after which a planned feature answers to red_errors: the end of the day limits.GATES_SINCE."""
    return time.mktime(time.strptime(limits.GATES_SINCE, "%Y-%m-%d")) + 86400


def planned_before_gates(path):
    """The design of a feature planned on or before limits.GATES_SINCE keeps its acceptance as written."""
    want = os.path.abspath(path).replace("\\", "/")
    return any(f.get("design") == want and f.get("t", 0) < gates_since() for f in load()["features"].values())


def scenario_of(text):
    """The subject of a design or brief: the first `Scenarios/….scn` its acceptance names (else the first anywhere)."""
    for body in (section(text, "Приёмка"), section(text, "Сценарий"), text):
        m = _SCN.search(body or "")
        if m:
            return m.group(0)
    return None


def cause_of(text):
    m = _CAUSE.search(text)
    return m.group(1).strip() if m else ""


def has_threshold(scn_path):
    """The scenario file carries a `Порог <frame> <metric> <op> <number>` step: it can go red on its own."""
    try:
        with open(scn_path, encoding="utf-8", errors="replace") as f:
            return bool(_SCN_THRESHOLD.search(f.read()))
    except OSError:
        return False


def red_errors(text):
    """G1: done is a number seen RED before code. A design («## Приёмка») or a fix brief («## Сценарий») names a
    threshold per frame and the run of the scenario on the current build that fails it."""
    body = section(text, "Приёмка") or section(text, "Сценарий") or text
    errs = []
    if not _THRESHOLD.search(body):
        errs.append("нет строки «Порог [кадр]: метрика оп число» — «готово» это число шага «Порог» сценария, а не слова "
                    "(«лучше эталона» = расстояние до кадра эталона по метрике)")
    m = _RED.search(body)
    if not m:
        errs.append("нет строки «Красный: <папка прогона>» — сценарий с шагами «Порог» сыгран ДО кода и упал")
        return errs
    run = _in_land(m.group(1))
    try:
        with open(os.path.join(run, "result.txt"), encoding="utf-8", errors="replace") as f:
            head = f.read(160).strip()
    except OSError:
        errs.append(f"«Красный: {m.group(1)}» — там нет result.txt: сыграй сценарий (play_scenario.py) и назови папку прогона")
        return errs
    if not head.startswith("FAIL"):
        errs.append(f"«Красный: {m.group(1)}» — прогон не красный («{head[:80]}»): порог, который уже проходит, ничего не "
                    "доказывает; мерь то, на что жалуются")
    return errs


def owned_chars(tree, files, reads=None):
    """Characters an engineer would read to know its owned files (a directory counts whole, a glob its matches);
    new files count 0. reads: {file: [[first, last], ...]} - declared line ranges; such a file counts only those."""
    total = 0
    for entry in files:
        entry = entry.strip()
        root = os.path.join(tree, entry)
        ranges = (reads or {}).get(entry)
        if ranges and os.path.isfile(root):
            with open(root, encoding="utf-8", errors="replace") as fh:
                lines = fh.readlines()
            total += sum(len(l) for a, b in ranges for l in lines[max(a - 1, 0):b])
            continue
        if os.path.isfile(root):
            total += os.path.getsize(root)
        elif os.path.isdir(root):
            for here, _, names in os.walk(root):
                total += sum(os.path.getsize(os.path.join(here, n)) for n in names)
        elif _wild(entry) and "/" in re.split(r"[*?\[]", entry)[0]:  # a glob under a named directory
            for here, _, names in os.walk(os.path.join(tree, re.split(r"[*?\[]", entry)[0].rpartition("/")[0])):
                rel = os.path.relpath(here, tree).replace("\\", "/")
                total += sum(os.path.getsize(os.path.join(here, n)) for n in names if matches(f"{rel}/{n}", entry))
    return total


def size_errors(text):
    """G3: every package of the design fits one engineer run - refused at the architect's hand-in, not at launch."""
    errs = []
    for letter, _, body in _PKG.findall(section(text, "Порядок") or ""):
        fm = _FILES.search(body)
        files = [norm_pat(x) for x in fm.group(1).split(",") if norm_pat(x)] if fm else []
        chars = owned_chars(limits.LAND_TREE, files, parse_reads(body))
        if chars > limits.PACKAGE_READ_CHARS:
            errs.append(f"пакет {letter}: его файлы {chars // 1000}k знаков > limits.PACKAGE_READ_CHARS "
                        f"({limits.PACKAGE_READ_CHARS // 1000}k) — раздели пакет или сузь «Файлы:» / «Читает: файл:строки»")
        steps = len(_STEP.findall(body))
        if steps > limits.PACKAGE_STEPS:
            errs.append(f"пакет {letter}: {steps} пунктов > limits.PACKAGE_STEPS ({limits.PACKAGE_STEPS}) — это больше "
                        "одного захода инженера: раздели пакет")
    return errs


def topic(state, scn):
    """The record of one subject (a scenario path), created empty."""
    return state.setdefault("topics", {}).setdefault(scn, {"tries": 0, "causes": [], "open": [], "log": []})


def _same(cause):
    return re.sub(r"\W+", " ", cause).strip().lower()


def topic_refusal(state, scn, text):
    """G2: one counter per scenario path, whatever the attempt is called. Try 1 answers to the «НЕ ДОКАЗАНО» rule;
    every later try needs a probe (`Замер:`), a noise floor below the bar (`Шум: a < порог b`) and a cause (`Причина:`) no earlier try named; at limits.TOPIC_TRIES
    the subject goes to the gauntlet (its BAR.md named in the text) or is dropped."""
    t = family_topic(state, scn, text)
    if not t or not t.get("tries"):
        return None
    bar = _BAR.search(text)
    if bar and os.path.isfile(_in_land(bar.group(0))):
        return None
    if t["tries"] >= limits.TOPIC_TRIES:
        return (f"тема {scn}: уже {t['tries']} неудачных попыток (limits.TOPIC_TRIES = {limits.TOPIC_TRIES}) — ещё один "
                "план или бриф починки не запускается: либо цикл gauntlet (путь к его BAR.md в тексте), либо "
                "studio.py drop с измеренным отказом.")
    if not _PROBE.search(text):
        return (f"тема {scn}: попытка {t['tries'] + 1} — нужна строка «Замер: Scenarios/….scn — что показал» "
                "(knock-out или замер сценарием), догадка второй раз не запускается.")
    noise = _NOISE.search(text)
    if not noise or float(noise.group(1)) >= float(noise.group(2)):
        return (f"тема {scn}: попытка {t['tries'] + 1} — нужна строка «Шум: <разброс двух прогонов неизменного кода> < "
                "порог <число шага Порог>»; шум не ниже порога = сперва чинится замер, не код (12-01: GRASS судили по шуму).")
    cause = cause_of(text)
    if not cause:
        return f"тема {scn}: попытка {t['tries'] + 1} — нужна строка «Причина: …», доказанная замером."
    why = fresh_instrument_refusal(t, scn, text)
    if why:
        return why
    if _same(cause) in {_same(c) for c in t.get("causes", [])}:
        return (f"тема {scn}: «Причина: {cause[:80]}» уже называлась в неудачной попытке — та же причина второй раз "
                "не чинится; докажи другую или сними тему.")
    return None


_KIND = re.compile(r"^\s*Дефект:\s*(\S+)", re.M)
_INSTR = re.compile(r"^\s*Прибор:\s*`?([^`\s]+)`?", re.M)
GPU_KINDS = ("пиксель", "время", "цена")


def fresh_instrument_refusal(t, scn, text):
    """AUDIT-3 #3: a later try on a pixel, temporal or cost defect brings an instrument of its own kind taken AFTER
    the last failed try - a scenario metric says WHAT is wrong, only a fresh instrument says WHERE."""
    kind = _KIND.search(text)
    if not kind or kind.group(1).lower() not in GPU_KINDS:
        return None
    last = max((e.get("t", 0) for e in t.get("log", []) if e.get("outcome") == "failed"), default=0)
    found = _INSTR.search(text)
    path = found.group(1).strip("\"'") if found else ""
    if not path or not os.path.exists(path):
        return (f"тема {scn}: попытка {t['tries'] + 1} на дефект вида «{kind.group(1)}» — нужен «Прибор:» этого вида "
                "(limits.DEFECT_KINDS), не только метрика сценария.")
    if os.path.getmtime(path) <= last:
        return (f"тема {scn}: «Прибор: {path}» старше прошлой красной попытки — сними прибор заново на текущем коде "
                "(навык desert-engine-debuggers).")
    return None


TOPIC_LINE = re.compile(r"^\s*Тема:\s*(\S[^\n]*?)\s*$", re.M)


def subject_family(scn, text=""):
    """AUDIT-3 #9: the subject is the `Тема:` line of the design or brief when it has one (a renamed scenario does not
    reset the count); otherwise Scenarios/Foliage/GRASS-FLICKER-SRC.scn -> Scenarios/Foliage/GRASS-FLICKER."""
    named = TOPIC_LINE.search(text or "")
    if named:
        return "topic:" + named.group(1).strip().lower()
    head, name = os.path.split(scn.replace("\\", "/"))
    return head + "/" + "-".join(os.path.splitext(name)[0].split("-")[:2])


ROOT_LINE = _ROOT = re.compile(r"(?m)^\s*Корень:\s*\S")


def root_refusal(state, scn, kind, model, effort, text):
    """Lead 12-04: a subject that landed limits.ROOT_AFTER_LANDINGS fixes within limits.ROOT_WINDOW_DAYS is fixed by
    its residues no more. The next architect is Fable at effort xhigh hunting the root over the whole path; a fix
    brief names the root design it carries out («Корень:»)."""
    if not scn or kind not in ("architect", "fixer"):
        return None
    family, since = subject_family(scn), time.time() - limits.ROOT_WINDOW_DAYS * 86400
    landed = sorted({e["code"] for k, t in (state.get("topics") or {}).items() if subject_family(k) == family
                     for e in t.get("log", []) if e.get("outcome") == "landed" and e.get("t", 0) >= since})
    if len(landed) < limits.ROOT_AFTER_LANDINGS:
        return None
    lacks = [n for n, ok in (("«Корень:» (исходная причина по всему тракту, не следующий остаток)", _ROOT.search(text)),
                             ('model: "fable"', kind != "architect" or "fable" in (model or "").lower()),
                             ('effort: "xhigh"', kind != "architect" or (effort or "") in ("xhigh", "max"))) if not ok]
    if not lacks:
        return None
    return (f"тема {family}: за {limits.ROOT_WINDOW_DAYS} дн. уже сели {len(landed)} починки ({', '.join(landed)}) — "
            f"остатки больше не чинятся по одному (лид 12-04). Нужно: {'; '.join(lacks)}.")


def family_topic(state, scn, text=""):
    """AUDIT-3 #9: the tries of every scenario path of one subject (its `Тема:` line, or the first two words of the
    scenario name) counted together, so a renamed scenario does not reset the count."""
    fam = subject_family(scn, text)
    rows = [t for k, t in (state.get("topics") or {}).items()
            if k == scn or subject_family(k) == fam or t.get("theme") == fam]
    if not rows:
        return None
    return {"tries": sum(t.get("tries", 0) for t in rows),
            "causes": [c for t in rows for c in t.get("causes", [])],
            "open": [c for t in rows for c in t.get("open", [])],
            "log": sorted((e for t in rows for e in t.get("log", [])), key=lambda e: e.get("t", 0))}


def topic_record(state, scn, code, cause, outcome, text=""):
    """open: @p code starts a try on the subject; failed: its acceptance was red (a try is counted, the cause kept);
    dropped: counted unless its failure already was; landed: closed. Written by studio.py only."""
    if outcome not in TOPIC_OUTCOMES:
        raise ValueError(f"topic_record: outcome {outcome!r} is none of {TOPIC_OUTCOMES}")
    t = topic(state, scn)
    if TOPIC_LINE.search(text or ""):
        t["theme"] = subject_family(scn, text)
    last = next((e["outcome"] for e in reversed(t["log"]) if e["code"] == code), "")
    if outcome == "open":
        if code not in t["open"]:
            t["open"].append(code)
    else:
        if outcome == "failed" or (outcome == "dropped" and last != "failed"):
            t["tries"] += 1
            if cause and _same(cause) not in {_same(c) for c in t["causes"]}:
                t["causes"].append(cause[:200])
        if outcome != "failed" and code in t["open"]:
            t["open"].remove(code)
    t["log"].append({"code": code, "outcome": outcome, "cause": cause[:200], "t": int(time.time())})
    del t["log"][:-20]


def unlanded_refusal(text):
    """G5: while more stale branches are pushed and not in dev than .claude/unlanded_baseline allows, only a
    landing («ПОСАДКА: …») starts. The count is not_in_dev.py's; the baseline only falls (`not_in_dev.py --update`)."""
    if text.lstrip().startswith("ПОСАДКА:"):
        return None
    try:
        with open(UNLANDED_BASELINE, encoding="utf-8") as f:
            base = int(f.read().strip())
        r = subprocess.run([sys.executable, os.path.join(_HERE, "not_in_dev.py"), "--count"], capture_output=True,
                           text=True, encoding="utf-8", errors="replace", timeout=120, cwd=os.path.dirname(_HERE))
        count = int(r.stdout.strip())
    except (OSError, ValueError, subprocess.SubprocessError) as e:
        return f"счёт непосаженных веток не получен ({e}): python .claude/tools/not_in_dev.py --count и {UNLANDED_BASELINE}"
    if count > base:
        return (f"непосаженных веток старше limits.STALE_BRANCH_H ({limits.STALE_BRANCH_H} ч): {count} > {base} "
                "(.claude/unlanded_baseline) — сначала посади или сними (studio.py drop; список: not_in_dev.py --all); "
                "запускается только заход, чей текст начинается с «ПОСАДКА:».")
    return None


def ratchet_count(tree, rev="HEAD"):
    """`Порог` steps of the scenarios committed at @p rev - the size of the ratchet suite (G6); None when git cannot say."""
    rc, out = git(tree, "grep", "-c", "-E", "-e", "^[[:space:]]*Порог[[:space:]]", rev, "--", "Scenarios")
    if rc not in (0, 1) or (rc == 1 and out):
        return None
    return sum(int(l.rsplit(":", 1)[1]) for l in out.splitlines() if ":" in l and l.rsplit(":", 1)[1].isdigit())


# ---- state ----------------------------------------------------------------------------------------------------------
def _read_state(path):
    try:
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def load():
    """The state; a torn file (12-15: a BSOD left pipeline.json as zeros) falls back to the last good copy, and the
    torn bytes are kept aside so the next save never silently replaces the only evidence with an empty state."""
    s = _read_state(limits.PIPELINE)
    if s is None and os.path.exists(limits.PIPELINE):
        torn = "%s.torn-%d" % (limits.PIPELINE, int(time.time()))
        if not any(n.startswith(os.path.basename(limits.PIPELINE) + ".torn-") for n in os.listdir(limits.STUDIO_HOME)):
            shutil.copyfile(limits.PIPELINE, torn)
        s = _read_state(limits.PIPELINE + ".bak")
        print("[pipeline] %s is unreadable; state taken from %s.bak (%s)" % (
            limits.PIPELINE, limits.PIPELINE, "found" if s is not None else "missing too - empty state"), file=sys.stderr)
    if s is None:
        s = {}
    s.setdefault("v", 1)
    for k in ("features", "runs", "stalls", "topics"):
        s.setdefault(k, {})
    s.setdefault("board_queue", [])
    s.setdefault("night_until", 0)
    return s


def _save(s):
    now = time.time()
    for r in s["runs"].values():
        if not r.get("t1") and now - r.get("t0", 0) > limits.RUNNING_MAX_AGE_H * 3600:
            r["t1"], r["outcome"] = now, "died"  # its session ended without a stop: shown as handed in, not accepted
            if r.get("type") not in WRITERS:
                r["accepted"] = now
    live = {a: r for a, r in s["runs"].items() if not r.get("accepted")}
    done = sorted(((r.get("t0", 0), a) for a, r in s["runs"].items() if r.get("accepted")))[-limits.RUNS_KEEP:]
    s["runs"] = dict(live, **{a: s["runs"][a] for _, a in done})
    os.makedirs(limits.STUDIO_HOME, exist_ok=True)
    tmp = "%s.%d.tmp" % (limits.PIPELINE, os.getpid())
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(s, f, ensure_ascii=False, indent=1)
        f.flush()
        os.fsync(f.fileno())  # without it a crash after the rename leaves the new name over unwritten (zero) pages
    if _read_state(limits.PIPELINE) is not None:
        shutil.copyfile(limits.PIPELINE, limits.PIPELINE + ".bak")  # the last good state, read when the main file is torn
    os.replace(tmp, limits.PIPELINE)


@contextlib.contextmanager
def locked():
    """Read-modify-write under a lock file: parallel hooks of parallel agents write the same state."""
    os.makedirs(limits.STUDIO_HOME, exist_ok=True)
    lock = limits.PIPELINE + ".lock"
    held = False
    for _ in range(60):
        try:
            os.close(os.open(lock, os.O_CREAT | os.O_EXCL | os.O_WRONLY))
            held = True
            break
        except FileExistsError:
            try:
                if time.time() - os.path.getmtime(lock) > 10:  # its owner died
                    os.remove(lock)
                    continue
            except OSError:
                pass
            time.sleep(0.05)
        except OSError:
            break
    s = load()
    try:
        yield s
        _save(s)
    finally:
        if held:
            try:
                os.remove(lock)
            except OSError:
                pass


# ---- runs -----------------------------------------------------------------------------------------------------------
def register_launch(s, agent_id, code, kind):
    s["runs"][agent_id] = {"code": code, "type": kind, "t0": time.time(), "t1": 0, "accepted": 0, "outcome": ""}
    feat, pkg = split_code(s, code)
    if pkg and kind == "engineer":
        s["features"][feat]["packages"][pkg]["state"] = "running"


def mark_stopped(s, agent_id, kind="", code=""):
    """The run handed in. A run the launch hook did not see (no agent id in the tool response) is recorded here."""
    run = s["runs"].get(agent_id)
    if not run and code:
        run = s["runs"][agent_id] = {"code": code, "type": kind, "t0": time.time(), "t1": 0, "accepted": 0, "outcome": ""}
    if not run or run.get("t1"):
        return None
    run["t1"] = time.time()
    if run["type"] not in WRITERS:
        run["accepted"] = run["t1"]  # a design, a review or an acceptance report is read, not accepted
    feat, pkg = split_code(s, run["code"])
    if pkg and run["type"] == "engineer" and s["features"][feat]["packages"][pkg].get("state") == "running":
        s["features"][feat]["packages"][pkg]["state"] = "handed"
    event("stop", run["code"], agent_id, run["type"])
    return run


def resume(s, agent_id):
    """SendMessage woke a stopped agent: it is live again."""
    run = s["runs"].get(agent_id)
    if run and run.get("t1"):
        run.update(t1=0, accepted=0, t0=time.time())
        feat, pkg = split_code(s, run["code"])
        if pkg and run["type"] == "engineer":
            s["features"][feat]["packages"][pkg]["state"] = "running"


def stall_of(s, code):
    return (s.get("stalls") or {}).get(code, {}).get("n", 0)


def event(name, code, agent_id="", tags=""):
    """One row of the pipeline's history; `studio.py report` reads it."""
    try:
        os.makedirs(limits.STUDIO_HOME, exist_ok=True)
        new = not os.path.exists(limits.EVENTS)
        with open(limits.EVENTS, "a", newline="", encoding="utf-8") as fh:
            w = csv.writer(fh)
            if new:
                w.writerow(["ts", "event", "code", "agent_id", "tags"])
            w.writerow([int(time.time()), name, code, agent_id, tags])
    except OSError:
        pass


def boot_time():
    """Epoch seconds of the machine's last boot (0 when unknown): an agent launched before it died with the machine."""
    try:
        import ctypes
        ctypes.windll.kernel32.GetTickCount64.restype = ctypes.c_uint64
        return time.time() - ctypes.windll.kernel32.GetTickCount64() / 1000.0
    except (AttributeError, OSError):
        return 0.0


def is_live(run):
    # 12-16: a BSOD at 20:36 left AA-ONE "live" and refused its relaunch - a run older than the boot is dead.
    t0 = run.get("t0", 0)
    return not run.get("t1") and t0 > boot_time() and time.time() - t0 < limits.RUNNING_MAX_AGE_H * 3600


def live_runs(s):
    return {a: r for a, r in s["runs"].items() if is_live(r) and r.get("type") not in NOT_COUNTED}


def run_of(s, code):
    """(agent_id, run) of the latest not-yet-accepted run launched as @p code (else the latest run), or (None, None).
    Two runs under one code (a fix, then its reviewer) are accepted one per call, oldest pending first never hidden."""
    runs = [(r.get("t0", 0), a) for a, r in s["runs"].items() if r.get("code") == code]
    pending = [h for h in runs if not s["runs"][h[1]].get("accepted")]
    stopped = [h for h in pending if s["runs"][h[1]].get("t1")]  # a reviewer still running must not take the engineer's accept
    hits = sorted(stopped or pending or runs)
    return (hits[-1][1], s["runs"][hits[-1][1]]) if hits else (None, None)


def unaccepted(s):
    """Codes of writer runs that stopped and were not accepted by `studio.py accept`."""
    return sorted({r["code"] for r in s["runs"].values()
                   if r.get("t1") and not r.get("accepted") and r.get("type") in WRITERS})


# ---- features and ownership -------------------------------------------------------------------------------------------
def split_code(s, code):
    """(feature, package letter) for CODE-A of a planned feature; (feature, None) for the feature; else (None, None)."""
    if code in s["features"]:
        return code, None
    m = re.match(r"^(.+)-([A-Z])(?:-(?:REV|FIX)\d*)?$", code or "")
    if m and m.group(1) in s["features"] and m.group(2) in s["features"][m.group(1)].get("packages", {}):
        return m.group(1), m.group(2)
    return None, None


def in_flight(s):
    return {c: f for c, f in s["features"].items() if f.get("stage") not in ("done", "dropped")}


def landing(s):
    return any(f.get("stage") in ("build", "accept", "land") for f in s["features"].values())


def package_of_path(s, path):
    """(feature, letter, repo-relative path) when @p path lies inside a package's tree."""
    p = (path or "").replace("\\", "/")
    if re.match(r"^/[a-z]/", p):
        p = p[1].upper() + ":" + p[2:]
    low = p.lower()
    for code, feat in in_flight(s).items():
        for letter, pk in feat.get("packages", {}).items():
            tree = pk.get("tree", "").lower().rstrip("/")
            if tree and low.startswith(tree + "/"):
                return code, letter, p[len(tree) + 1:]
    return None, None, None


def owner_of(feat, rel):
    """"contract", a package letter, or None for a file nobody owns."""
    if any(matches(rel, c) for c in feat.get("contract", [])):
        return "contract"
    for letter, pk in sorted(feat.get("packages", {}).items()):
        if any(matches(rel, x) for x in pk.get("files", [])):
            return letter
    return None


def edit_refusal(s, path):
    """Text when an Edit/Write inside a package tree touches a file that package does not own, else None."""
    code, letter, rel = package_of_path(s, path)
    if not code:
        return None
    owner = owner_of(s["features"][code], rel)
    if owner == "contract":
        return (f"{rel} — заголовок контракта {code}: пакет его не правит. Не хватает контракта — остановись и напиши в "
                "отчёте строку «CONTRACT-BREAK: файл — что нужно»; контракт меняет architect одним коммитом для всех пакетов.")
    if owner and owner != letter:
        return (f"{rel} принадлежит пакету {code}-{owner}, твой пакет {code}-{letter} (владение файлами, дизайн «Порядок»). "
                "Нужна правка там — строка «NEEDS: файл — что» в отчёте; свой код пиши в своих файлах.")
    return None


def overlap_refusal(s, feat_code, letter):
    """Text when the package's files overlap a package another LIVE run owns (any feature), else None."""
    mine = s["features"][feat_code]["packages"][letter]["files"]
    live_codes = {r["code"] for r in live_runs(s).values()}
    for code, feat in in_flight(s).items():
        for other, pk in feat.get("packages", {}).items():
            if (code, other) == (feat_code, letter) or f"{code}-{other}" not in live_codes:
                continue
            hit = [(x, y) for x in mine for y in pk.get("files", []) if overlap(x, y)]
            if hit:
                return (f"пересечение владения файлами: {feat_code}-{letter} берёт {hit[0][0]}, а им уже владеет живой заход "
                        f"{code}-{other} ({hit[0][1]}). Дождись его сдачи или перепланируй пакеты.")
    return None


def plan_refusal(s, code, text=None):
    """Text when a new feature may not enter the pipeline (WIP limit, an old unlanded feature, and with the design's
    @p text: its subject is open under another code, out of tries, or the unlanded ratchet is up), else None."""
    flying = {c: f for c, f in in_flight(s).items() if c != code}
    old = sorted(c for c, f in flying.items() if time.time() - f.get("t", 0) > limits.FEATURE_MAX_AGE_H * 3600)
    if old:
        return (f"не посажены дольше limits.FEATURE_MAX_AGE_H ({limits.FEATURE_MAX_AGE_H} ч): {', '.join(old)} — сначала "
                "доведи их до dev или сними честно: studio.py drop <КОД> \"причина\" (владелец 11-26).")
    if len(flying) >= limits.FEATURES_IN_FLIGHT:
        return (f"в полёте {len(flying)} фич (limits.FEATURES_IN_FLIGHT = {limits.FEATURES_IN_FLIGHT}): "
                f"{', '.join(sorted(flying))}. Сначала посади одну.")
    if text is None:
        return None
    scn = scenario_of(text)
    if scn:
        held = sorted(c for c in (s.get("topics") or {}).get(scn, {}).get("open", []) if c != code and c in flying)
        if held:
            return (f"тема {scn} уже в полёте под кодом {', '.join(held)}: посади его или сними (studio.py drop <КОД> "
                    "\"причина\") — вторая попытка по той же жалобе не начинается рядом с непосаженной.")
        why = topic_refusal(s, scn, text)
        if why:
            return why
    return unlanded_refusal(text)


# worktree/merge/checkout touch the whole tree: 60 s timed out on the Windows HDD
SLOW_GIT = {"worktree", "merge", "checkout"}


def git(tree, *args):
    try:
        r = subprocess.run(["git", "-C", tree] + list(args), capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=600 if args and args[0] in SLOW_GIT else 60)
        return r.returncode, r.stdout.strip()
    except (OSError, subprocess.SubprocessError) as e:
        return 1, str(e)


def changed_files(tree, base):
    """Repo-relative files the tree changed since @p base, committed or not."""
    _, committed = git(tree, "diff", "--name-only", f"{base}..HEAD")
    _, dirty = git(tree, "status", "--porcelain", "--untracked-files=all")
    files = set(committed.split("\n")) | {l[3:].split(" -> ")[-1].strip('"') for l in dirty.split("\n") if len(l) > 3}
    return sorted(f for f in files if f)


def ownership(s, feat_code, letter):
    """(violations [(file, owner)], strays [file]) of a package's tree against the design's ownership."""
    feat = s["features"][feat_code]
    pk = feat["packages"][letter]
    bad, stray = [], []
    # a package that merged the int branch into its tree carries its own base (feature base + that int head)
    for f in changed_files(pk["tree"], pk.get("base") or feat.get("base") or limits.TRUNK):
        owner = owner_of(feat, f)
        if owner is None:
            stray.append(f)
        elif owner != letter:
            bad.append((f, owner))
    return bad, stray


# ---- board queue and digest -------------------------------------------------------------------------------------------
def queue_board(s, code, status, line):
    s["board_queue"] = [q for q in s["board_queue"] if q["code"] != code or q.get("sent")]
    s["board_queue"].append({"code": code, "status": status, "line": line[:300], "t": time.time(), "sent": 0})


def board_debt(s):
    """(count, age of the oldest in hours) of card updates not yet written to the board."""
    q = s["board_queue"]
    return len(q), ((time.time() - min(x["t"] for x in q)) / 3600 if q else 0)


def floor():
    try:
        with open(limits.FLOOR_FILE) as f:
            return int(f.read().strip() or 0)
    except OSError:
        return limits.DEFAULT_MIN_AGENTS
    except ValueError:
        return 0


def night(s):
    return s.get("night_until", 0) if s.get("night_until", 0) > time.time() else 0


def next_work(s):
    """Launchable codes: packages of features at stage `code` that are planned or handed in unfinished."""
    out = []
    for code, feat in sorted(in_flight(s).items(), key=lambda kv: kv[1].get("t", 0)):
        if feat.get("stage") == "code":
            out += [f"{code}-{l}" for l, pk in sorted(feat["packages"].items()) if pk.get("state") == "planned"]
    return out


def digest(s):
    """The lead's whole view of the pipeline in at most 15 lines; injected at every session start and compact."""
    lines = []
    flying = in_flight(s)
    live = live_runs(s)
    cap = limits.NIGHT_MAX_AGENTS if night(s) else limits.MAX_AGENTS
    n, age = board_debt(s)
    lines.append(f"[studio] фич в полёте {len(flying)}/{limits.FEATURES_IN_FLIGHT}; агентов {len(live)}/{cap} "
                 f"(пол {limits.NIGHT_MIN_AGENTS if night(s) else floor()}); доска: в очереди {n}"
                 + (f", старейшая {age:.1f} ч" if n else "") + ("; НОЧНОЙ РЕЖИМ" if night(s) else ""))
    for code, feat in sorted(flying.items(), key=lambda kv: kv[1].get("t", 0))[:8]:
        hours = (time.time() - feat.get("t", 0)) / 3600
        pk = " ".join(f"{l}:{p.get('state')}" for l, p in sorted(feat.get("packages", {}).items()))
        late = " ПРОСРОЧЕНА" if hours > limits.FEATURE_MAX_AGE_H else ""
        lines.append(f"  {code} [{feat.get('stage')}] {hours:.0f} ч{late} {pk} → " +
                     NEXT.get(feat.get("stage"), "").format(c=code) + (f" | {feat['note']}" if feat.get("note") else ""))
    wait = unaccepted(s)
    if wait:
        lines.append("  сдали, не приняты: " + " ".join(wait[:10]) + " → studio.py accept <КОД>")
    other = sorted({r["code"] for r in live.values()} - {f"{c}-{l}" for c, f in flying.items() for l in f.get("packages", {})})
    if other:
        lines.append("  идут вне фич: " + " ".join(other[:10]))
    return "\n".join(lines[:15])


def observer_due():
    """Why the process observer should run now, or "" (owner 12-01: an agent watches the process, not the owner).
    Due when the pipeline moved since its last run and that run is limits.OBSERVE_EVERY_H old, or at once when a
    scenario path has spent all but one of its tries (G2) - the moment a course correction is still cheap."""
    last = 0.0
    try:
        with open(limits.OBSERVER_LOG, encoding="utf-8") as f:
            for line in f:
                last = max(last, json.loads(line).get("t", 0))
    except (OSError, ValueError):
        pass
    worn = [scn for scn, t in load().get("topics", {}).items()
            if t.get("tries", 0) >= limits.TOPIC_TRIES - 1 and any(e.get("t", 0) > last and e.get("outcome") != "seed" for e in t.get("log", []))]
    if worn:
        return f"попытки на исходе: {' '.join(os.path.basename(w) for w in worn[:3])}"
    if time.time() - last < limits.OBSERVE_EVERY_H * 3600:
        return ""
    try:
        with open(limits.EVENTS, encoding="utf-8") as f:
            moved = sum(1 for row in csv.DictReader(f) if int(row["ts"]) > last)
    except (OSError, ValueError, KeyError):
        moved = 0
    return f"{moved} событий конвейера с прошлого обзора" if moved else ""
