#!/usr/bin/env python3
"""agent_guard — the hook that ENFORCES how agents are launched and how they spend their context.

One process per hook event. `decide(data)` is a pure function of the event (plus the state files), so the
self-check replays known-bad calls in-process: no child processes, no log rows, one line of output.

Rules live by subject (numbers: limits.py; pipeline and ownership: pipeline.py):
  guard_launch.py - the lead's launches (code, ceiling, disk, model, tries, briefs, the instrument before a fix).
  guard_shell.py  - git, push, the lead's own waste, routine steps through scripts/Dev, the editor.
  this file       - dispatch; the lead's Notion and SendMessage rules; board = Notion tools only; worker = call budget
                    with a finishing window, no helper agents except Explore on haiku, no long sleep, no .claude edits
                    or commits, no asset or build-tree removal, FILE OWNERSHIP inside a package tree; stop = report
                    length, the run is marked handed in, an architect's design must be a parallel plan.
How a worker reads and searches is a preference (cheat sheet), not a refusal (audit 12-08, Н5).
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import limits
import pipeline as P
import guard_launch as L
from guard_launch import READ_ONLY_AGENTS, BRIEF_PATH, code_of, base_code, lead_launch_refusal
from guard_shell import (GIT_COMMIT, direct_entry_refusal, oasis_agent_refusal, lead_waste_refusal, push_refusal, runs_editor, script_rule,
                         staged_claude_files)

for _stream in (sys.stdin, sys.stdout, sys.stderr):
    _stream.reconfigure(encoding="utf-8")

DRY = False  # the self-check: no state files, no log
FEATURE_LANE = ("engineer", "architect", "reviewer")
SLEEP = re.compile(r"\bsleep\s+(\d+)")
DESIGN_PATH = re.compile(r"(?:[A-Za-z]:)?/[^\s'\"`;|&]*DESIGN[A-Za-z0-9_.-]*\.md")
WORKTREE = re.compile(r"(/Users/[^\s\"']+/DesertEngine-[A-Za-z0-9]+"
                      r"|(?:[A-Za-z]:|/[a-z])[/\\](?:DesertEngine-[A-Za-z0-9]+|wt[/\\][A-Za-z0-9_.-]+))(?=[/\\\s\"']|$)")
LEAD_ONLY_RUNS = re.compile(r"(?:^|[;&|(]\s*|\b(?:bash|sh)\s+)\S*(?:scripts/CI/CheckTidy\.sh|scripts/CI/CheckGluedText\.sh|handoff_check\.sh|\.claude/tools/land_batch\.py)\b")
CI_WAIT = re.compile(r"\bgh\s+(run\s+watch|pr\s+checks\b[^;&|]*--watch)|"
                     r"\b(while|until|for)\b[^\n]*\bgh\s+(run|pr)\b|\bgh\s+(run|pr)\b[^\n]*\bsleep\b")
UNCOUNTED_WAIT = re.compile(r"^\s*python3?\s+\S*studio\.py\s+wait\b")
ALWAYS_ALLOWED_AFTER_LIMIT = re.compile(r"^\s*(cd [^;&]+&&\s*)?(git\s|python3? \.claude/tools/studio\.py accept\s)")
ASSET_RM = re.compile(r"(\b(rm|unlink|shred)\b[^;&|]*|\bfind\b[^;&|]*-delete\b[^;&|]*|\bxargs\b[^;&|]*\brm\b[^;&|]*)"
                      r"(Content/|\.(demat|stmesh|skmesh|detex|desce|deimport|deanim|deprefab|decloudtype|dclayout)\b)")
BUILD_RM = re.compile(r"\brm\s+-[a-zA-Z]*r[a-zA-Z]*\s+[^;&|]*\bbuild(/|\s|$)")
AGENT_ID = re.compile(r"agentId\"?\s*[:=]\s*\"?([0-9a-z]{8,})")
RESUMED_ID = re.compile(r"resumedAgentId\"?\s*[:=]\s*\"?([0-9a-z]{8,})")

def cheat_sheet(lane):
    warn, soft, hard = lane
    return (f"""[agent_guard] ПРАВИЛА ЗАХОДА (каждый отказ хука стоит полного вызова — не пробуй запрещённое):
- архитектура: эталон кода — паттерны C++ (навык desert-engine-architecture); UE — только вид и техники рендера. Без бюджетов-заглушек, мостов и угадываний; не влезает — REMAINDER.md, не компромисс.
- дешевле всего: имя — scripts/Dev/sym.sh <Имя> (--refs <Имя> — использования); код — диапазоном (grep -n → Read offset/limit); широкий поиск — Explore на haiku.
- дефект: причина — из прибора (навык desert-engine-debuggers), не из кадра.
- пакет фичи: правишь только файлы строки «Файлы:» своего брифа; заголовок контракта не трогаешь (CONTRACT-BREAK в отчёт); чужой файл — NEEDS в отчёт.
- не собираешь, не запускаешь тесты, не ждёшь CI: коммит «wip: <КОД> код готов» + push; сборка пачки и приёмка — у лида. Перед сдачей: python scripts/Dev/arch_census.py.
- dev вливается только scripts/Dev/merge_dev.sh; сцены — scripts/Dev/migrate.sh; редактор — python .claude/tools/play_scenario.py <ДЕРЕВО> <.scn>.
- долгое — run_in_background + python .claude/tools/studio.py wait <output-файл>; sleep ≤ {limits.MAX_SLEEP} с; ход в ожидании уведомления не заканчивай.
- лимиты (limits.py): вызовов {soft} (+{hard - soft} только на финальный шаг), отчёт ≤ {limits.REPORT_MAX_LINES} непустых строк — подробности в файл.""")


def transcript_of(data):
    """The worker's own transcript: the hook names it, or it sits under the session's subagents/ folder."""
    p = data.get("agent_transcript_path")
    if p:
        return p
    main, aid = data.get("transcript_path"), data.get("agent_id")
    if not main or not aid:
        return None
    return os.path.join(os.path.splitext(main)[0], "subagents", f"agent-{aid}.jsonl")


def context_of(data):
    """Tokens of the worker's context at its last request (input + cache read + cache write); 0 if unknown."""
    p = transcript_of(data)
    if not p or not os.path.exists(p):
        return 0
    try:
        with open(p, "rb") as fh:
            fh.seek(max(0, os.path.getsize(p) - limits.CONTEXT_TAIL_BYTES))
            tail = fh.read().decode("utf-8", errors="replace").splitlines()
    except OSError:
        return 0
    for line in reversed(tail):
        if '"usage"' not in line:
            continue
        try:
            u = json.loads(line).get("message", {}).get("usage") or {}
        except ValueError:
            continue
        return u.get("input_tokens", 0) + u.get("cache_read_input_tokens", 0) + u.get("cache_creation_input_tokens", 0)
    return 0


def lane_of(agent_type):
    return (limits.FEATURE_CALLS, limits.FEATURE_READ_LINES) if agent_type in FEATURE_LANE else \
           (limits.FIX_CALLS, limits.FIX_READ_LINES)


# ---- state and log --------------------------------------------------------------------------------------------------
def log(data, agent, decision, note=""):
    if DRY:
        return
    try:
        os.makedirs(limits.STUDIO_HOME, exist_ok=True)
        if os.path.exists(limits.GUARD_LOG) and os.path.getsize(limits.GUARD_LOG) > 20 * 1024 * 1024:
            os.replace(limits.GUARD_LOG, limits.GUARD_LOG + ".1")
        tin = data.get("tool_input") or {}
        with open(limits.GUARD_LOG, "a", encoding="utf-8") as f:
            f.write(json.dumps({"t": time.time(), "agent": agent, "type": data.get("agent_type"),
                                "tool": data.get("tool_name"), "decision": decision, "note": note[:200],
                                "cmd": str(tin.get("command") or tin.get("file_path") or tin.get("pattern") or "")
                                [:160 if decision == "deny" else 100]}) + "\n")
    except OSError:
        pass


def load_state(agent):
    path = os.path.join(limits.AGENT_STATE, f"{agent}.json")
    if DRY:
        return {"calls": 0}, path
    try:
        with open(path) as f:
            return json.load(f), path
    except (OSError, ValueError):
        return {"calls": 0}, path


def save_state(state, path):
    if DRY:
        return
    try:
        os.makedirs(limits.AGENT_STATE, exist_ok=True)
        with open(path, "w") as f:
            json.dump(state, f)
    except OSError:
        pass


def map_digest(lane, map_path=None, tree=None):
    """CODEMAP's index (every '## ' heading with its line number) and its hand-written Notes section."""
    map_path = map_path or os.path.join(limits.REPO, ".claude", "CODEMAP.md")
    try:
        lines = open(map_path, encoding="utf-8").read().split("\n")
    except OSError:
        return "[agent_guard] .claude/CODEMAP.md is missing — tell the lead; do not search the tree instead.\n" + cheat_sheet(lane)
    index = [f"{i + 1}: {l}" for i, l in enumerate(lines) if l.startswith("## ")]
    if tree:
        return (f"[agent_guard] КАРТА ТВОЕЙ ВЕТКИ (дерево {tree}): {map_path} — в ней и новые папки задачи. Читай СВОЙ "
                f"раздел диапазоном. Разделы (строка: заголовок):\n" + "\n".join(index))
    notes, inside = [], False
    for l in lines:
        if l.startswith("## "):
            inside = l.startswith("## Notes")
        elif inside and l.strip():
            notes.append(l)
    return ("[agent_guard] КАРТА ПРОЕКТА (.claude/CODEMAP.md). Разделы (строка: заголовок):\n" + "\n".join(index) +
            "\nЗаметки карты:\n" + "\n".join(notes[:40]) +
            "\nПрочитай СВОЙ раздел диапазоном (sed -n 'A,Bp' .claude/CODEMAP.md). "
            "Поиск по многим файлам — Agent(subagent_type \"Explore\", model \"haiku\").\n" + cheat_sheet(lane))


HOT_RELOADED = re.compile(r"/(Editor/Resources|Projects)/", re.I)


def live_scenario_refusal(path, jobs_root=None):
    """A refusal when @p path is content the editor hot-reloads (shaders, materials, assets) in a tree an Oasis
    scenario job is playing on right now. 12-16: a shader edited beside AA-MATRIX was reloaded mid-run against an
    unbuilt binding and culled the grass from 200 of its 256 frames."""
    p = path.replace("\\", "/")
    if not HOT_RELOADED.search(p):
        return None
    root = jobs_root or os.path.join(os.path.expanduser(limits.PANEL_HOME.replace("\\", "/")), "jobs")
    try:
        ids = sorted(os.listdir(root))[-20:]
    except OSError:
        return None
    for job in ids:
        d = os.path.join(root, job)
        if os.path.exists(os.path.join(d, "rc")):
            continue
        try:
            argv = json.load(open(os.path.join(d, "argv.json"), encoding="utf-8")).get("argv") or []
            pid = int(open(os.path.join(d, "pid")).read().strip())
        except (OSError, ValueError, json.JSONDecodeError):
            continue
        if not any("play_scenario" in str(a) for a in argv) or not pid_alive(pid):
            continue
        tree = next((str(a).replace("\\", "/").rstrip("/") for a in argv[3:4]), "")
        if tree and p.lower().startswith(tree.lower() + "/"):
            return (f"Сценарий {job} играет на {tree}: редактор подхватит эту правку на лету посреди прогона "
                    f"(шейдер, материал, ассет). Дождись конца прогона (oasis.py wait {job}) или правь в другом дереве.")
    return None


def pid_alive(pid):
    if os.name == "nt":
        out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True,
                             errors="replace").stdout
        return str(pid) in out
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def lead_pre(data, s):
    tool, tin = data.get("tool_name") or "", data.get("tool_input") or {}
    if tool in ("Edit", "Write", "MultiEdit", "NotebookEdit"):
        return live_scenario_refusal(str(tin.get("file_path") or ""))
    if tool in ("Bash", "PowerShell"):
        cmd = str(tin.get("command") or "")
        if data.get("panel_job"):  # an Oasis job (studio_panel api.PANEL_JOB_KEY): the server already holds the GPU/build class for it
            return push_refusal(cmd, data.get("cwd") or "")
        return (direct_entry_refusal(cmd, data) or lead_waste_refusal(cmd)
                or push_refusal(cmd, data.get("cwd") or ""))
    if tool == "Agent":
        return lead_launch_refusal(tin, s())
    if tool.startswith("mcp__notion__") or (tool == "ToolSearch" and "notion" in str(tin.get("query") or "").lower()):
        return ("Notion из сессии лида не трогается: доска — python .claude/tools/studio.py board (запись) и "
                ".claude/tools/notion_board.py card|find|queue|counts|sync (чтение); Wiki — Agent(subagent_type: \"board\").")
    if tool == "SendMessage":
        target = str(tin.get("to") or tin.get("recipient") or tin.get("agent_id") or "").strip()
        ids = [target] + [a for a, r in s()["runs"].items() if r.get("code") == target]
        calls = max([load_state(a)[0].get("calls", 0) for a in ids if re.fullmatch(r"[\w.-]+", a)] or [0])
        if calls > limits.CONTINUE_MAX:
            return (f"агент {target} уже сделал {calls} вызовов (> limits.CONTINUE_MAX = {limits.CONTINUE_MAX}) — не "
                    "продолжать: свежий агент по «## NEXT» его REMAINDER.")
    return None


def lead_post(data):
    """Launch and resume are registered here, by the hook: the lead writes no event by hand."""
    tool, tin = data.get("tool_name") or "", data.get("tool_input") or {}
    resp = json.dumps(data.get("tool_response"), ensure_ascii=False)
    if tool == "Agent":
        kind, code, m = (tin.get("subagent_type") or "general-purpose").lower(), code_of(str(tin.get("prompt") or "")), AGENT_ID.search(resp)
        if m and code and kind not in P.NOT_COUNTED:
            with P.locked() as s:
                P.register_launch(s, m.group(1), code, kind)
            P.event("launch", code, m.group(1), kind)
    elif tool == "SendMessage":
        m = RESUMED_ID.search(resp)
        if m:
            with P.locked() as s:
                P.resume(s, m.group(1))


def worker_pre(data, agent, agent_type, state, s):
    """The refusal text for a worker's call, or None. Mutates @p state (saved by the caller)."""
    (warn, soft, hard), read_lines = lane_of(agent_type)
    tool, tin = data.get("tool_name", ""), data.get("tool_input") or {}
    cmd = tin.get("command", "") if tool == "Bash" else ""
    if not UNCOUNTED_WAIT.match(cmd):
        state["calls"] = state.get("calls", 0) + 1
    calls = state.get("calls", 0)
    if not state.get("ctx_capped_at") and context_of(data) >= limits.CONTEXT_MAX[1]:
        state["ctx_capped_at"] = calls  # owner 11-27: a fat context closes the run like the call cap does
    if state.get("ctx_capped_at"):
        soft, hard = min(soft, state["ctx_capped_at"] - 1), min(hard, state["ctx_capped_at"] - 1 + limits.CONTEXT_FINISH_CALLS)

    if soft < calls <= hard:  # the finishing window: scenario, frames, commit, push, REMAINDER
        same = bool(cmd) and state.get("finish_last") == cmd
        state["finish_rep"] = state.get("finish_rep", 1) + 1 if same else 1
        state["finish_last"] = cmd
        if tool in ("Edit", "MultiEdit", "NotebookEdit", "Grep", "Glob", "Agent") or state["finish_rep"] >= 3:
            return (f"Вызов {calls}: после {soft} — только финальный шаг до {hard} (сценарий, кадры, коммит, пуш, REMAINDER); "
                    "правки, поиск и одна команда трижды подряд запрещены.")
    if calls > hard and not (tool in ("SendMessage", "Write") or (tool == "Bash" and ALWAYS_ALLOWED_AFTER_LIMIT.match(cmd))):
        return (f"Лимит {hard} вызовов исчерпан ({calls}). Закоммить и запушь сделанное, запиши REMAINDER.md (файл:строка) "
                "в корне дерева, `studio.py accept <КОД> wip` и отчитайся; остаток уйдёт свежему агенту.")

    if tool == "Agent":
        kind = (tin.get("subagent_type") or "general-purpose").lower()
        child = code_of(str(tin.get("prompt") or ""))
        chain = kind == "reviewer" and agent_type in P.WRITERS and child.endswith("-REV")
        if chain:  # owner 11-27: the worker drives its own chain, the lead wakes once (limits.CHAIN_REVIEWS)
            if tin.get("run_in_background"):
                return "Свой reviewer — на переднем плане (без run_in_background): иначе уведомление будит лида."
            if kind == "reviewer":
                state["reviews"] = state.get("reviews", 0) + 1
            if kind == "reviewer" and state["reviews"] > limits.CHAIN_REVIEWS:
                return f"Больше limits.CHAIN_REVIEWS ({limits.CHAIN_REVIEWS}) ревью за заход: сдай как есть, accept stuck."
            return None
        if kind != "explore":
            return ("Рабочий помощник запрещён: разрешены Explore на haiku и свой reviewer («You are agent <КОД>-REV», на переднем плане). "
                    "Не влезает — коммит, пуш, REMAINDER.")
        if (tin.get("model") or "").lower() != "haiku":
            return "Explore запускается на haiku: Agent(subagent_type: \"Explore\", model: \"haiku\", ...)."
        state["explored"] = True
    if tool == "Bash":  # STUDIO-PANEL D6: GPU, build and capture only through Oasis; an agent asks run/capture/passdiff/triage
        why = direct_entry_refusal(cmd, data) or oasis_agent_refusal(cmd)
        if why:
            return why
    if tool == "Bash" and BUILD_RM.search(cmd):
        return "Дерево сборки не удаляется: rm -rf build стоит полной пересборки пачки. Сборка — у лида."
    if tool == "Bash" and ASSET_RM.search(cmd):
        return ("Ассеты проекта (Content/, .demat/.stmesh/.detex/.desce/…) из шелла не удаляются: через редактор (проверка "
                "ссылок) или строкой в REMAINDER — удаляет лид.")

    if tool in ("Edit", "Write", "MultiEdit", "NotebookEdit"):
        path = tin.get("file_path") or ""
        if "/.claude/" in path.replace("\\", "/"):
            return "Файлы .claude/ (хуки, навыки, агенты) правит только лид."
        live = live_scenario_refusal(path)
        if live:
            return live
        owned = P.edit_refusal(s(), path)
        if owned:
            return owned
    if tool != "Bash":
        return None

    denial = script_rule(cmd, data.get("cwd") or "") or push_refusal(cmd, data.get("cwd") or "")
    if denial:
        return denial
    if GIT_COMMIT.search(cmd) and staged_claude_files(cmd, data.get("cwd")):
        return "В коммите есть файлы .claude/ — их коммитит только лид: git restore --staged .claude && git checkout -- .claude"
    for m in SLEEP.finditer(cmd):
        if int(m.group(1)) > limits.MAX_SLEEP:
            return (f"sleep {m.group(1)} > {limits.MAX_SLEEP} с: кэш истекает через 5 минут и весь контекст пишется заново. "
                    "Жди кусками: python .claude/tools/studio.py wait <файл> [--marker ТЕКСТ].")
    if LEAD_ONLY_RUNS.search(cmd):
        return "CheckTidy, CheckGluedText, handoff и land_batch.py гоняет только лид."
    if CI_WAIT.search(cmd):
        return "CI не ждёшь: запушь, назови id прогона в отчёте (gh run list --branch <ветка> --limit 1, один раз) и заканчивай."
    if re.search(r"DESERT_EDITOR_MANUAL|DESERT_SCENARIO\s*=", cmd) or (runs_editor(cmd) and "run_capped" not in cmd):
        return ("Живой редактор агент поднимает только python .claude/tools/play_scenario.py <ДЕРЕВО> <Scenarios/…/КОД.scn> "
                "[--hold]: доказательство = сценарий, один редактор за раз.")
    return None


def worker_post(data, agent, agent_type, state, path):
    """additionalContext for a worker after a call, or None."""
    lane, _ = lane_of(agent_type)
    warn, soft, hard = lane
    if not state.get("map_shown"):
        state["map_shown"] = True
        save_state(state, path)
        return map_digest(lane)
    pin = data.get("tool_input") or {}
    tm = WORKTREE.search(pin.get("command", "") or pin.get("file_path", "") or "")
    tree = tm.group(1).replace("\\", "/") if tm else None
    if tree and os.name == "nt" and re.match(r"^/[a-z]/", tree):
        tree = tree[1].upper() + ":" + tree[2:]
    committed = data.get("tool_name") == "Bash" and GIT_COMMIT.search(pin.get("command", "") or "")
    if tree and os.path.isdir(tree) and (not state.get("branch_map") or committed):
        first = not state.get("branch_map")
        out = os.path.join(limits.STUDIO_HOME, "maps", agent + "-CODEMAP.md")
        os.makedirs(os.path.dirname(out), exist_ok=True)
        gen = os.path.join(os.path.dirname(os.path.abspath(__file__)), "gen_codemap.py")
        try:
            subprocess.run([sys.executable, gen], cwd=tree, env=dict(os.environ, CODEMAP_OUT=out), capture_output=True, timeout=30)
        except (OSError, subprocess.SubprocessError):
            pass
        state["branch_map"] = out
        save_state(state, path)
        if os.path.exists(out):
            return map_digest(lane, out, tree) if first else "[agent_guard] Карта дерева пересобрана после коммита: " + out
    if data.get("tool_name") == "Bash" and pin.get("run_in_background"):
        m = re.search(r"Output is being written to: (\S+)", json.dumps(data.get("tool_response", "")))
        return ("[agent_guard] Задача в фоне. НЕ заканчивай ход в ожидании уведомления: простой > 5 мин сбрасывает кэш. Жди: "
                "python .claude/tools/studio.py wait " + (m.group(1).rstrip("\\.\"") if m else "<output-файл>") + " [--marker ТЕКСТ].")
    calls = state.get("calls", 0)
    ctx = context_of(data)
    if ctx >= limits.CONTEXT_MAX[0] and not state.get("ctx_warned"):
        state["ctx_warned"] = True
        save_state(state, path)
        return (f"[agent_guard] Контекст {ctx // 1000}k, предел {limits.CONTEXT_MAX[1] // 1000}k: на нём открывается только "
                "финальный шаг. Доделай ТЕКУЩИЙ шаг, закоммить, запушь; остаток — REMAINDER.md для свежего агента.")
    if calls >= warn:
        return (f"[agent_guard] Вызов {calls}/{soft} (+{hard - soft} только на финальный шаг). Доделай ТЕКУЩИЙ шаг, новый крупный "
                "не начинай; закоммить, запушь, отчитайся. Остаток — REMAINDER.md (файл:строка, что на что, что проверено): "
                "продлений нет.")
    return None


# ---- stop -----------------------------------------------------------------------------------------------------------
def last_report_text(data):
    text = data.get("last_assistant_message")
    if isinstance(text, str) and text.strip():
        return text
    for key in ("agent_transcript_path", "transcript_path"):
        p = data.get(key)
        if not p or not os.path.exists(p):
            continue
        last = ""
        with open(p, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                try:
                    m = json.loads(line).get("message", {})
                except ValueError:
                    continue
                if isinstance(m, dict) and m.get("role") == "assistant" and isinstance(m.get("content"), list):
                    parts = [c.get("text", "") for c in m["content"] if isinstance(c, dict) and c.get("type") == "text"]
                    if any(t.strip() for t in parts):
                        last = "\n".join(parts)
        if last:
            return last
    return ""


def subagent_stop(data):
    """("block", reason) for a report that must be rewritten, else None. The run is marked handed in either way."""
    kind = (data.get("agent_type") or "").lower()
    named = re.search(r"agent-([0-9a-f]{8,})\.jsonl$", str(data.get("agent_transcript_path") or ""))
    aid = named.group(1) if named else (data.get("agent_id") or "")
    if kind == "explore" or (named and data.get("agent_id") and named.group(1) != data.get("agent_id")):
        return None  # a discovery agent, or a worker's own child: nothing is handed to the lead
    text = last_report_text(data)
    if not data.get("stop_hook_active"):
        lines = [l for l in text.splitlines() if l.strip()]
        if len(lines) > limits.REPORT_MAX_LINES:
            # The hook keeps the long text itself (AUDIT-2 5.1: 48 % of agents paid a Write turn for it), so the
            # agent's one extra turn is only the short report naming this file.
            keep = os.path.join(os.path.expanduser("~/.claude/studio/reports"), f"{aid or 'agent'}.md")
            os.makedirs(os.path.dirname(keep), exist_ok=True)
            with open(keep, "w", encoding="utf-8") as fh:
                fh.write(text)
            log(data, aid or "?", "block", f"report {len(lines)} lines")
            return ("block", f"[agent_guard] Отчёт {len(lines)} непустых строк, предел limits.REPORT_MAX_LINES = "
                    f"{limits.REPORT_MAX_LINES}. Полный текст уже сохранён в {keep} - ничего не записывай, "
                    f"просто ответь коротким отчётом (итог, цифры, остаток) со ссылкой на этот файл.")
        design = DESIGN_PATH.search(text) if kind == "architect" else None
        if design and os.path.isfile(design.group(0)):
            errs = P.design_errors(design.group(0))
            if errs:
                log(data, aid or "?", "block", "design: " + errs[0])
                return ("block", f"[agent_guard] Дизайн {design.group(0)} не планируется (studio.py plan откажет):\n- " +
                        "\n- ".join(errs) + "\nИсправь «## Порядок»: «### Контракт» + 1.." + str(limits.MAX_PACKAGES) +
                        " «### Пакет A — имя» со строками «Файлы:» и «Закрывает:», пакеты параллельны и не пересекаются по файлам;"
                        " каждое отличие закрыто одним пакетом, файл сценария из «## Приёмка» — в «Файлы:» одного пакета.")
    if aid and kind not in P.NOT_COUNTED and not DRY:
        with P.locked() as s:
            P.mark_stopped(s, aid, kind, code_of(text) or "")
    return None


# ---- dispatch -------------------------------------------------------------------------------------------------------
def decide(data, s=None):
    """(kind, text) with kind in deny | block | context, or None. @p s: a pipeline state to judge against (self-check)."""
    cache = {}

    def state_now():
        if "s" not in cache:
            cache["s"] = s if s is not None else P.load()
        return cache["s"]

    event = data.get("hook_event_name") or "PreToolUse"
    agent, agent_type = data.get("agent_id"), (data.get("agent_type") or "").lower()
    if event == "SubagentStop":
        return subagent_stop(data)
    if event == "SubagentStart":
        if not agent or agent_type in P.NOT_COUNTED:
            return None
        state, path = load_state(agent)
        state["map_shown"] = True
        save_state(state, path)
        return ("context", map_digest(lane_of(agent_type)[0]))
    if not agent:  # the lead's own session
        if event == "PreToolUse":
            why = lead_pre(data, state_now)
            if why:
                log(data, "lead", "deny", why)
                return ("deny", "[agent_guard] Лид: " + why)
        elif event == "PostToolUse" and not DRY:
            lead_post(data)
        return None
    if agent_type == "board":
        name = str(data.get("tool_name") or "")
        if event == "PreToolUse" and name not in ("ToolSearch", "Read") and not name.startswith("mcp__notion__"):
            log(data, agent, "deny", "board tool")
            return ("deny", f"[agent_guard] Агент board работает только с Notion, вызов {name} запрещён.")
        return None
    if agent_type == "explore":
        return None
    state, path = load_state(agent)
    if event == "PostToolUse":
        text = worker_post(data, agent, agent_type, state, path)
        return ("context", text) if text else None
    why = worker_pre(data, agent, agent_type, state, state_now)
    save_state(state, path)
    log(data, agent, "deny" if why else "allow", why or "")
    return ("deny", "[agent_guard] " + why) if why else None


def emit(event, verdict):
    if not verdict:
        return
    kind, text = verdict
    if kind == "deny":
        out = {"hookSpecificOutput": {"hookEventName": "PreToolUse", "permissionDecision": "deny", "permissionDecisionReason": text}}
    elif kind == "block":
        out = {"decision": "block", "reason": text}
    else:
        out = {"hookSpecificOutput": {"hookEventName": event, "additionalContext": text}}
    sys.stdout.write(json.dumps(out, ensure_ascii=False))


# ---- self-check -----------------------------------------------------------------------------------------------------
def self_check():
    """Replays known-bad calls through decide(); returns (names that bite, names that failed)."""
    global DRY
    DRY = True
    tmp = tempfile.mkdtemp(prefix="agent_guard_selfcheck_").replace("\\", "/")
    write = lambda name, text: (open(f"{tmp}/{name}", "w", encoding="utf-8").write(text), f"{tmp}/{name}")[1]
    os.makedirs(f"{tmp}/red"), os.makedirs(f"{tmp}/green")
    write("red/result.txt", "FAIL порог f mean got 0.5 need < 0.1\n"), write("green/result.txt", "PASS\n")
    red = f"Порог [f]: mean < 0.1\nКрасный: {tmp}/red\n"  # G1: the threshold and the run that shows it red
    sections = "## Эталон\nx\n## Отличия\n- **D1.** a — `A.cpp:1`\n- **D2.** b — `B.cpp:1`\n## Вопросы\nнет\n## Архитектура\nx\n"
    accept = f"## Приёмка\nСценарий: Scenarios/F/F.scn\nДо: {tmp}\nШум: 0.1\nТогда [f]: x\n" + red
    pa, pb = "### Пакет A — a\nФайлы: Desert/A/\nЗакрывает: D1\n", "### Пакет B — b\nФайлы: Desert/B/, Scenarios/F/F.scn\nЗакрывает: D2\n"
    good = write("GOOD-DESIGN.md", sections + "## Порядок\n" + pa + pb + accept)
    lost = write("LOST-DESIGN.md", sections + "## Порядок\n" + pa + pb.replace("Закрывает: D2\n", "Закрывает: D1\n") + accept)
    serial = write("SERIAL-DESIGN.md", sections + "## Порядок\n" + pa + "1. день 2: пакет B после пакета A\n" + pb + accept)
    clash = write("CLASH-DESIGN.md", sections + "## Порядок\n" + pa + pb.replace("Desert/B/", "Desert/A/X.cpp") + accept)
    pk = lambda files, state="planned": {"name": "x", "files": files, "tree": f"{tmp}/wt/F-", "state": state}
    s = {"v": 1, "night_until": 0, "board_queue": [], "topics": {}, "stalls": {"STUCK": {"head": "", "n": 9}},
         "features": {"F": {"stage": "code", "t": time.time(), "contract": ["Desert/F/Api.hpp"], "base": "x",
                            "packages": {"A": dict(pk(["Desert/A/"]), tree=f"{tmp}/wt/F-A"),
                                         "B": dict(pk(["Desert/B/"]), tree=f"{tmp}/wt/F-B")}},
                      "G": {"stage": "code", "t": time.time(), "contract": [], "base": "x",
                            "packages": {"A": dict(pk(["Desert/A/Sub/"]), tree=f"{tmp}/wt/G-A")}}},
         "runs": {"live1": {"code": "F-A", "type": "engineer", "t0": time.time(), "t1": 0}}}
    serial_no = iter(range(1000))  # one file per case: two cases of one code must not share a brief
    brief = lambda code, design, extra="": write(f"{next(serial_no)}-{code}-BRIEF.md", f"## Дизайн\n{design}\n## Пакет\nКод: {code}\n## Сценарий\n"
                                                 f"Тогда [f]: x\n## Сделать\n1. a\n{extra}")
    cap = write("cap.ngfx-capture", "x")  # an instrument artifact (section 4 of the audit 12-08)
    write("frame.png", "x"), write("GOALS.md", "# g\n## 2. Трава\n")
    log = write("editor.log", "[PawnProbe] p1 inside=1\n")
    os.makedirs(f"{tmp}/run/frames/scn-1", exist_ok=True)
    stacks = write("run/frames/scn-1/hang-stacks.txt", "thread 1\n")
    pd_bare = write("passdiff-bare.txt", "GBuffer#0 a: rel 0.1 hot 0.2\n")
    pd_one = write("passdiff-one.txt", f"# passdiff capture={cap} frames=5,5 region=0 0 1 1 skipped=0\n")
    pd_ok = write("passdiff-ok.txt", f"# passdiff capture={cap} frames=5,6 region=0 0 1 1 skipped=0\nfirst: X\n")
    L.GOALS_MD = f"{tmp}/GOALS.md"
    fix = lambda name, do, scen=None, tool=None, cause="Причина: проход «GrassAA» пишет ресурс HistoryColor\n", kind="пиксель", then="x": write(
        name + "-BRIEF.md", (f"Прибор: {cap if tool is None else tool}\n" if tool != "" else "") + cause +
        (f"Дефект: {kind}\n" if kind else "") +
        f"## Архитектура\nЭталон: a\nВарианты: b\nВыбор: c\n## Сценарий\nТогда [f]: {then}\n"
        f"{red if scen is None else scen}## Сделать\n{do}")
    launch = lambda code, path, kind="engineer", **kw: {"tool_name": "Agent", "tool_input": dict(
        {"subagent_type": kind, "prompt": f"You are agent {code}. Your brief: {path}."}, **kw)}
    sub = lambda tool, **tin: {"tool_name": tool, "tool_input": tin, "agent_id": "selfcheck", "agent_type": "general-purpose"}
    bash = lambda cmd, **kw: sub("Bash", command=cmd, **kw)
    bad = {
        "overlapping file ownership": launch("G-A", brief("G-A", good)),
        "a serial plan over days": launch("F-B", brief("F-B", serial)),
        "packages of one design overlap": launch("F-B", brief("F-B", clash)),
        "a difference no package closes": launch("F-B", brief("F-B", lost)),
        "engineer without a planned package": launch("NEW-A", brief("NEW-A", good)),
        "engineer with isolation": launch("F-B", brief("F-B", good), isolation="worktree"),
        "edit of another package's file": sub("Edit", file_path=f"{tmp}/wt/F-B/Desert/A/X.cpp"),
        "edit of a contract header": sub("Write", file_path=f"{tmp}/wt/F-B/Desert/F/Api.hpp"),
        "second run with a live code": launch("F-A", brief("F-A", good)),
        "launch without a code": {"tool_name": "Agent", "tool_input": {"subagent_type": "fixer", "prompt": "review it"}},
        "lead launches a second reviewer": {"tool_name": "Agent", "tool_input": {"subagent_type": "reviewer", "prompt": "You are agent F-A-REV. Review."}},
        "launch without a brief": {"tool_name": "Agent", "tool_input": {"subagent_type": "fixer", "prompt": "You are agent X-1. Do it."}},
        "fat fix brief": launch("X-2", fix("X-2", "1. a\n2. b\n3. c\n"), "fixer"),
        "fix brief without a scenario": launch("X-3", write("X-3-BRIEF.md", "## Сделать\n1. a\n"), "fixer"),
        "fix brief without a red scenario": launch("X-7", fix("X-7", "1. a\n", scen=""), "fixer"),
        "fix brief whose red run passes": launch("X-8", fix("X-8", "1. a\n", scen=red.replace("/red", "/green")), "fixer"),
        "stalled code without a rethink": launch("STUCK", fix("STUCK", "1. a\n"), "fixer"),
        "sonnet": launch("X-4", fix("X-4", "1. a\n"), "fixer", model="sonnet"),
        "lead cuts a merge with timeout": {"tool_name": "Bash", "tool_input": {"command": "timeout 100 git merge --no-ff x"}},
        "lead reads a whole diff": {"tool_name": "Bash", "tool_input": {"command": "cd x && git diff -U2 a..b -- '*.cpp'"}},
        "lead prints 48k chars": {"tool_name": "Bash", "tool_input": {"command": "cat f | head -c 48000"}},
        "lead queries Notion": {"tool_name": "mcp__notion__notion-query-data-sources", "tool_input": {"query": "SELECT 1"}},
        "lead loads Notion schemas": {"tool_name": "ToolSearch", "tool_input": {"query": "select:mcp__notion__notion-fetch"}},
        "int branch push": {"tool_name": "Bash", "tool_input": {"command": "git push origin int/b9"}},
        "board agent runs Bash": {"tool_name": "Bash", "tool_input": {"command": "ls"}, "agent_id": "b", "agent_type": "board"},
        "long sleep": bash("sleep 600"),
        "agent spawns a worker": sub("Agent", subagent_type="general-purpose", prompt="x"),
        "explore not on haiku": sub("Agent", subagent_type="Explore", prompt="x"),
        "architect without a goal": sub("Agent", subagent_type="architect", prompt="You are agent GOAL-X\nсделай лучше."),
        "agent removes assets": bash("rm Projects/Desert/Content/Materials/a.demat"),
        "agent removes the build tree": bash("rm -rf build"),
        "edit .claude": sub("Edit", file_path="/x/.claude/tools/agent_guard.py"),
        "agent runs tidy": bash("bash scripts/CI/CheckTidy.sh abc"), "agent runs tests": bash("bash scripts/MacOS/RunTests.sh"),
        "agent waits for CI": bash("gh run watch 1 --exit-status"),
        "CI poll loop": bash("for i in $(seq 20); do gh run view 1 --json status; sleep 10; done"),
        "editor outside a scenario": bash("cd Editor && ../build/Bin/Debug/Editor"),
        "editor manual flag": bash("DESERT_EDITOR_MANUAL=1 python .claude/tools/run_capped.py build/Bin/Debug/Editor.exe"),
        "fixer without an instrument": launch("X-10", fix("X-10", "1. a\n", tool=""), "fixer"),
        "fixer without a named cause": launch("X-11", fix("X-11", "1. a\n", cause=""), "fixer"),
        "an instrument that is a frame": launch("X-12", fix("X-12", "1. a\n", tool=f"{tmp}/frame.png"), "fixer"),
        "an instrument that does not exist": launch("X-13", fix("X-13", "1. a\n", tool=f"{tmp}/none.ngfx-capture"), "fixer"),
        "fixer on a flicker defect with a log": launch("X-20", fix("X-20", "1. a\n", tool=log, kind="логика", then="no grass flicker"), "fixer"),
        "defect brief without a kind": launch("X-21", fix("X-21", "1. a\n", kind=""), "fixer"),
        "passdiff without a header": launch("X-22", fix("X-22", "1. a\n", tool=pd_bare, kind="время"), "fixer"),
        "passdiff over one frame": launch("X-23", fix("X-23", "1. a\n", tool=pd_one, kind="время"), "fixer"),
        "a capture for a temporal defect without passdiff": launch("X-24", fix("X-24", "1. a\n", kind="время"), "fixer"),
        "cause that lists candidates": launch("X-25", fix("X-25", "1. a\n", cause="Причина: unmeasured, candidates a.cpp:1 b.cpp:2\n"), "fixer"),
        "cause that is the bare word pass": launch("X-26", fix("X-26", "1. a\n", cause="Причина: pass\n"), "fixer"),
        "an instrument that is a directory": launch("X-27", fix("X-27", "1. a\n", tool=f"{tmp}/run"), "fixer"),
        "second GPU program while one runs": {"tool_name": "Bash", "tool_input": {
            "command": "\"$NG/ngfx-capture.exe\" -e Runtime.exe -n 2 < /dev/null"}},
        "passdiff replay while one runs": {"tool_name": "Bash", "tool_input": {
            "command": "python .claude/tools/ngfx.py passdiff cap.ngfx-capture 1 2 --region 0 0 1 1"}},
        "a defect design with Фича and no instrument": {"tool_name": "Agent", "tool_input": {
            "subagent_type": "architect", "model": "opus",
            "prompt": "You are agent DEF-4.\nФича: Трава\nДефект: время\nЦель: x\nСцена: Scenarios/T/D4.scn\nЧисло: d < 1\nНе входит: y"}},
        "architect on a defect without an instrument": {"tool_name": "Agent", "tool_input": {
            "subagent_type": "architect", "model": "opus",
            "prompt": "You are agent DEF-1.\nЦель: x\nСцена: Scenarios/T/D.scn\nЧисло: d < 1\nНе входит: y"}},
        "architect on a feature not in GOALS": {"tool_name": "Agent", "tool_input": {
            "subagent_type": "architect", "model": "opus",
            "prompt": "You are agent DEF-2.\nФича: Погода\nЦель: x\nСцена: Scenarios/T/D.scn\nЧисло: d < 1\nНе входит: y"}},
    }
    legal = {
        "engineer on a planned package": launch("F-B", brief("F-B", good)),
        "small fix brief": launch("X-5", fix("X-5", "1. a\n"), "fixer"),
        "lead launches the board agent": {"tool_name": "Agent", "tool_input": {"subagent_type": "board", "prompt": "tails"}},
        "board agent queries Notion": {"tool_name": "mcp__notion__notion-query-data-sources", "tool_input": {"query": "SELECT 1"},
                                       "agent_id": "b", "agent_type": "board"},
        "edit of an own file": sub("Edit", file_path=f"{tmp}/wt/F-B/Desert/B/Y.cpp"),
        "edit of an unowned file": sub("Edit", file_path=f"{tmp}/wt/F-B/Desert/New/Z.cpp"),
        "lead reads a diff stat": {"tool_name": "Bash", "tool_input": {"command": "git diff --shortstat a..b"}},
        "lead runs a merge": {"tool_name": "Bash", "tool_input": {"command": "git merge --no-ff x"}},
        "heredoc that mentions a header": bash("cat > notes.md <<'EOF'\nsee Desert/X.hpp\nEOF\ngrep -n x notes.md"),
        "worker waits with studio.py": bash("python .claude/tools/studio.py wait out.txt --marker DONE"),
        "architect on a GOALS feature": {"tool_name": "Agent", "tool_input": {
            "subagent_type": "architect", "model": "opus",
            "prompt": "You are agent NEW-1.\nФича: Трава\nЦель: x\nСцена: Scenarios/T/N.scn\nЧисло: d < 1\nНе входит: y"}},
        "architect on a defect with an instrument": {"tool_name": "Agent", "tool_input": {
            "subagent_type": "architect", "model": "opus",
            "prompt": f"You are agent DEF-3.\nПрибор: {cap}\nДефект: пиксель\nЦель: x\nСцена: Scenarios/T/D3.scn\nЧисло: d < 1\nНе входит: y"}},
        "import refusal with a log line": launch("X-30", fix("X-30", "1. a\n", tool=log, kind="отказ", cause="Причина: Importer.cpp:106\n"), "fixer"),
        "camera logic with probe lines": launch("X-31", fix("X-31", "1. a\n", tool=log, kind="логика", cause="Причина: SpringArm.cpp:40\n"), "fixer"),
        "hang stacks inside the run frames directory": launch("X-32", fix("X-32", "1. a\n", tool=stacks, kind="зависание", cause="Причина: Jobs.cpp:9\n"), "fixer"),
        "temporal defect with a headed passdiff": launch("X-33", fix("X-33", "1. a\n", tool=pd_ok, kind="время", then="no grass flicker"), "fixer"),
        "flicker word outside the acceptance lines": launch("X-34", fix("X-34", "1. a\nНе входит: flicker\n", tool=log, kind="отказ", cause="Причина: Importer.cpp:106\n"), "fixer"),
        "heredoc that names ngfx.py": {"tool_name": "Bash", "tool_input": {
            "command": "python - <<'EOF'\nprint('run `python .claude/tools/ngfx.py passes`')\nEOF"}},
        "read-only grep whose pattern names Runtime": {"tool_name": "Bash", "tool_input": {
            "command": "grep -n Runtime.exe S:/aftmp/runtime-calm.log | head -3"}},
        "landing fixer without an instrument": launch("X-14", fix("X-14", "1. a\n", tool="", cause=""), "fixer",
                                                      prompt="ПОСАДКА: merge fixes\nYou are agent X-14. Your brief: "
                                                             f"{tmp}/X-14-BRIEF.md."),
        "worker reads handoff_check.sh": bash("grep -n ok scripts/Dev/handoff_check.sh"),
    }
    failed = []
    real_free, L.free_gb = L.free_gb, lambda: 999.0  # the disk is not what is checked here
    real_build, L.build_running = L.build_running, lambda: None  # nor a build of this machine
    real_unlanded, L.unlanded_refusal = L.unlanded_refusal, lambda prompt: None  # nor the branches of this repository
    import guard_shell as GSH
    real_gpu, GSH.gpu_programs_running = GSH.gpu_programs_running, lambda: ["Runtime.exe"]  # a GPU program is alive
    try:
        for name, case in bad.items():
            verdict = decide(dict(case, hook_event_name="PreToolUse", cwd=tmp), s)
            if not verdict or verdict[0] != "deny":
                failed.append(name)
        for name, case in legal.items():
            verdict = decide(dict(case, hook_event_name="PreToolUse", cwd=tmp), s)
            if verdict:
                failed.append("REFUSED a legal call: " + name + " — " + verdict[1][:120])
        two = {"subagent_type": "acceptance", "prompt": "You are agent F-ACC\nplay Scenarios/F/A.scn, Scenarios/F/B.scn and Scenarios/F/C.scn"}
        if "ACCEPTANCE_RUNS" not in (lead_launch_refusal(two, s) or ""):
            failed.append("acceptance with two scenario runs")
        if "ACCEPTANCE_RUNS" not in (lead_launch_refusal(dict(two, prompt="You are agent F-ACC\nplay Scenarios/F/A.scn x3"), s) or ""):
            failed.append("acceptance with a repeated run")
        if "ACCEPTANCE_RUNS" in (lead_launch_refusal(dict(two, prompt="You are agent F-ACC\nplay Scenarios/F/A.scn"), s) or ""):
            failed.append("REFUSED a legal call: acceptance with one run")
        if not lead_launch_refusal(launch("F-B", brief("F-B", good))["tool_input"], s, disk_gb=1.0):
            failed.append("launch on a full disk")
        os.makedirs(f"{tmp}/wt/F-B/Desert/B", exist_ok=True)
        real_rc, L.remainder_commits = L.remainder_commits, lambda tree: 2
        try:
            old = brief("F-B", good)
            os.utime(old, (time.time() - 60, time.time() - 60))
            write("wt/F-B/REMAINDER.md", "## NEXT\nx\n")
            if not lead_launch_refusal(launch("F-B", old)["tool_input"], s):
                failed.append("third run of a package with the same brief")
            os.remove(f"{tmp}/wt/F-B/REMAINDER.md")
        finally:
            L.remainder_commits = real_rc
        real_br, L.build_running = L.build_running, lambda: "C:/aftmp/build_x.log"
        try:
            if not lead_launch_refusal({"subagent_type": "acceptance", "prompt": "You are agent X-ACC\nplay Scenarios/F/A.scn"}, s):
                failed.append("agent while a build runs")
        finally:
            L.build_running = real_br
        scn = "Scenarios/T/T.scn"  # G2: tries live in the injected state, keyed by the scenario path
        proof = f"\nЗамер: {scn} — flicker 0.4\nПричина: a cause no earlier try named"
        noisy = proof + "\nШум: 0.9 < порог 0.88"
        proof += "\nШум: 0.04 < порог 0.88"
        tried =lambda n: (lambda st: ([P.topic_record(st, scn, f"T-{k}", f"cause {k}", "dropped") for k in range(n)], st)[1])(
            dict(s, topics={}))
        ask = lambda tail: (lambda tin: dict(tin, prompt=f"{tin['prompt']}\nСценарий: {scn}{tail}"))(
            launch("T-9", fix("T-9", "1. a\n"), "fixer")["tool_input"])
        if not lead_launch_refusal(ask(""), tried(1)):
            failed.append("second try without a measurement")
        if lead_launch_refusal(ask(proof), tried(1)):
            failed.append("REFUSED a legal call: second try with a measurement and a new cause")
        if not lead_launch_refusal(ask(noisy), tried(1)):
            failed.append("second try judged on noise")
        if not lead_launch_refusal(ask(proof), tried(limits.TOPIC_TRIES)):
            failed.append("try at limits.TOPIC_TRIES")
        if lead_launch_refusal(ask(proof), tried(limits.TOPIC_TRIES - 1)):
            failed.append("REFUSED a legal call: try below limits.TOPIC_TRIES")
        # AUDIT-3 #9: a renamed scenario of one `Тема:` keeps the count
        theme = "\nТема: grass flicker"
        renamed = (lambda st: ([P.topic_record(st, "Scenarios/T/OTHER.scn", f"T-O-{k}", f"cause {k}", "dropped", theme)
                                for k in range(limits.TOPIC_TRIES)], st)[1])(dict(s, topics={}))
        if not lead_launch_refusal(ask(proof + theme), renamed):
            failed.append("fourth try on one topic under a renamed scenario")
        # AUDIT-3 #3: a later try on a pixel/temporal/cost defect brings an instrument newer than the red try
        stale = write("stale.ngfx-capture", "x")
        os.utime(stale, (1, 1))
        red_try = (lambda st: (P.topic_record(st, scn, "T-F", "cause f", "failed"), st)[1])(dict(s, topics={}))
        ask_old = (lambda tin: dict(tin, prompt=f"{tin['prompt']}\nСценарий: {scn}{proof}"))(
            launch("T-8", fix("T-8", "1. a\n", tool=stale), "fixer")["tool_input"])
        if not lead_launch_refusal(ask_old, red_try):
            failed.append("second try with a capture older than the red run")
        fresh = write("fresh.ngfx-capture", "x")
        os.utime(fresh, (time.time() + 5, time.time() + 5))
        ask_new = (lambda tin: dict(tin, prompt=f"{tin['prompt']}\nСценарий: {scn}{proof}"))(
            launch("T-7", fix("T-7", "1. a\n", tool=fresh), "fixer")["tool_input"])
        if lead_launch_refusal(ask_new, red_try):
            failed.append("REFUSED a legal call: second try with a fresh capture")
        landed = (lambda st: ([P.topic_record(st, f"Scenarios/T/T-R-{k}.scn", f"T-R-{k}", "", "landed")
                                for k in range(limits.ROOT_AFTER_LANDINGS)], st)[1])(dict(s, topics={}))
        residue = {"subagent_type": "architect", "prompt": "You are agent T-R-9.\nФича: Трава\nЦель: x\n"
                                                           "Сцена: Scenarios/T/T-R-SKY.scn\nЧисло: d < 1\nНе входит: y"}
        if not lead_launch_refusal(residue, landed):
            failed.append("a residue fix after two landings")
        if lead_launch_refusal(dict(residue, model="fable", effort="xhigh", prompt=residue["prompt"] + "\nКорень: x"), landed):
            failed.append("REFUSED a legal call: root hunt by Fable xhigh")
        if lead_launch_refusal(dict(residue, model="opus"), s):
            failed.append("REFUSED a legal call: architect on Opus")
        if not lead_launch_refusal({k: v for k, v in residue.items() if k != "model"}, s):
            failed.append("architect without a model")
        if not lead_launch_refusal(dict(residue, model="fable", effort="xhigh"), s):
            failed.append("xhigh without a root hunt")
        L.unlanded_refusal = lambda prompt: None if prompt.startswith("ПОСАДКА:") else "above .claude/unlanded_baseline"
        try:
            over = launch("X-9", fix("X-9", "1. a\n"), "fixer")["tool_input"]
            if "unlanded_baseline" not in (lead_launch_refusal(over, s) or ""):
                failed.append("launch above the unlanded baseline")
            redesign = {"subagent_type": "architect", "model": "fable", "prompt": "You are agent ARCHY-DR3. Redesign.\nЦель: x\nСцена: a.scn\nЧисло: d < 1\nНе входит: y"}
            if "unlanded_baseline" not in (lead_launch_refusal(redesign, s) or ""):
                failed.append("architect above the unlanded baseline")
            if lead_launch_refusal(dict(over, prompt="ПОСАДКА: merge fixes\n" + over["prompt"]), s):
                failed.append("REFUSED a legal call: landing launch above the unlanded baseline")
        finally:
            L.unlanded_refusal = lambda prompt: None
        import build_gate
        if not build_gate.agents_refusal({"runs": {"acc": {"code": "X-ACC", "type": "acceptance", "t0": time.time()}}}):
            failed.append("build beside agents")
        long_report = {"hook_event_name": "SubagentStop", "agent_type": "engineer", "agent_id": "x",
                       "last_assistant_message": "\n".join("line" for _ in range(limits.REPORT_MAX_LINES + 5))}
        if (subagent_stop(long_report) or ("",))[0] != "block":
            failed.append("long report")
        serial_stop = {"hook_event_name": "SubagentStop", "agent_type": "architect", "agent_id": "x",
                       "last_assistant_message": f"design: {serial}"}
        if (subagent_stop(serial_stop) or ("",))[0] != "block":
            failed.append("architect hands in a serial plan")
        direct = ["python .claude/tools/play_scenario.py S:/wt/X S:/wt/X/Scenarios/A.scn",
                  "BUILD_WHY=x bash .claude/tools/build_land.sh S:/wt/X S:/aftmp/b.log",
                  "\"$NG/ngfx-capture.exe\" --exe Editor.exe", "python .claude/tools/ngfx.py passdiff c.ngfx-capture 0 1",
                  "\"$NG/ngfx-ui.exe\" c.ngfx-capture", "python .claude/tools/studio.py ratchet S:/wt/X"]
        lead_bash = lambda c, **kw: dict({"hook_event_name": "PreToolUse", "tool_name": "Bash", "tool_input": {"command": c}}, **kw)
        if any((decide(lead_bash(c), s) or ("",))[0] != "deny" for c in direct):
            failed.append("direct entry without Oasis")
        if any(decide(lead_bash(c, panel_job="j1"), s) for c in direct):
            failed.append("REFUSED a legal call: an Oasis job")
        if (decide(lead_bash("python scripts/Dev/oasis.py build S:/wt/X", agent_id="w", agent_type="engineer"), s) or ("",))[0] != "deny":
            failed.append("agent builds through Oasis")
    finally:
        L.free_gb = real_free
        L.build_running = real_build
        L.unlanded_refusal = real_unlanded
        GSH.gpu_programs_running = real_gpu
        L.GOALS_MD = os.path.join(limits.REPO, ".claude", "GOALS.md")
        shutil.rmtree(tmp, ignore_errors=True)
        DRY = False
    return list(bad) + ["launch on a full disk", "third run of a package with the same brief",
                        "agent while a build runs", "second try without a measurement", "second try judged on noise","try at limits.TOPIC_TRIES",
                        "launch above the unlanded baseline", "architect above the unlanded baseline", "build beside agents", "long report", "architect hands in a serial plan",
                        "a residue fix after two landings", "xhigh without a root hunt", "architect without a model",
                        "direct entry without Oasis", "agent builds through Oasis"], failed


def main():
    if "--self-check" in sys.argv:
        names, failed = self_check()
        msg = (f"[agent_guard] self-check OK: {len(names)} known-bad calls refused ({', '.join(names)})." if not failed else
               f"[agent_guard] SELF-CHECK FAILED — these rules no longer bite: {'; '.join(failed)}. "
               "Restore .claude/tools/agent_guard.py from git history BEFORE launching any agent.")
        sys.stdout.write(json.dumps({"hookSpecificOutput": {"hookEventName": "SessionStart", "additionalContext": msg}},
                                    ensure_ascii=False))
        sys.exit(1 if failed and "--strict" in sys.argv else 0)
    try:
        data = json.load(sys.stdin)
    except ValueError:
        sys.exit(0)
    emit(data.get("hook_event_name") or "PreToolUse", decide(data))
    sys.exit(0)


if __name__ == "__main__":
    main()
