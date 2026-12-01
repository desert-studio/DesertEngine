#!/usr/bin/env python3
"""PreToolUse gate for builds (owner 2026-11-05: «надо как-то записать оптимизацию в протокол, чтобы не делаем по
1000 сборок на день»). LEAD_PROTOCOL «Сборка».

A build is one call of .claude/tools/build_land.sh <land tree> <log> [scn]. The gate allows it when
  - no build runs in the same tree, and fewer than limits.BUILD_MAX_PARALLEL builds run on the machine (owner 11-28:
    two at once, each in its own tree; a log with no <log>.rc written in the last limits.BUILD_RUNNING_S = running).
    Memory is not the gate's question: every build goes through the machine's one pool home (limits.BUILD_POOL_HOME),
    whose daemon admits each compile against the one memory budget, and
  - the previous build of the tree failed (compile-fix loop), or there is none, or at least MIN_MERGES merge
    commits landed since its HEAD, or the command carries BUILD_WHY="<reason>" (at most WHY_PER_DAY a day).
A command is judged by what each shell segment RUNS (its first word), not by the names it mentions: `tail build.log`,
`ls .claude/tools/build_land.sh` and `python x.py --log build_low.sh` are not builds, wherever they stand in a chain.
Agents never build. Any other build entry (build_win.sh, BuildWindows.bat, cmake --build, MSBuild, ninja, build_low*.sh) is
refused with the one allowed form. Every allowed build is written to LEDGER with its HEAD, log and reason.
"""
import json
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import limits

LAND_TREE = limits.LAND_TREE
LEDGER = limits.BUILD_LEDGER
MIN_MERGES = limits.BUILD_MIN_MERGES
WHY_PER_DAY = limits.BUILD_WHY_PER_DAY
RUNNING_SECONDS = limits.BUILD_RUNNING_S
MAX_PARALLEL = limits.BUILD_MAX_PARALLEL
LAND_PREFIX = limits.WORKTREE_ROOT.replace("\\", "/").rstrip("/") + "/LAND-"

ENTRY = re.compile(r"(?:^|[;&|(]\s*|\bbash\s+|\bsh\s+)(?:\S*/)?build_land\.sh\s+(\S+)\s+(\S+)")
FIRST = re.compile(r"(^|[/\\])(build_land\.sh|build_win\.sh|build_low(_run)?\.sh|BuildWindows\.bat|MSBuild(\.exe)?|ninja(\.exe)?)$", re.I)
RUNNERS = re.compile(r"^(bash|sh|cmd|cmd\.exe|powershell|pwsh|start|call|nice|exec|time|env|nohup)$", re.I)
HEREDOC = re.compile(r"<<-?\s*['\"]?(\w+)['\"]?[^\n]*\n.*?\n\1\b", re.S)
WHY = re.compile(r"BUILD_WHY=(\"[^\"]+\"|'[^']+'|\S+)")


def emit(decision, text):
    if decision == "deny":
        out = {"hookSpecificOutput": {"hookEventName": "PreToolUse", "permissionDecision": "deny",
                                      "permissionDecisionReason": text}}
    else:
        out = {"hookSpecificOutput": {"hookEventName": "PreToolUse", "additionalContext": text}}
    sys.stdout.write(json.dumps(out))
    sys.exit(0)


def build_segments(cmd):
    """The shell segments of @p cmd that RUN a build: the first word is the build entry itself or a runner of it."""
    out = []
    for segment in re.split(r"&&|\|\||[;|\n(]", HEREDOC.sub("", cmd)):
        words = segment.strip().split()
        while words and re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", words[0]):
            words = words[1:]
        while words and RUNNERS.match(words[0].strip("\"'")):
            words = [w for w in words[1:] if not re.match(r"^[-/][A-Za-z]+$", w)] if len(words) > 1 else []
            words = words if not words or not re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", words[0]) else words[1:]
        if not words:
            continue
        run = " ".join(words)
        first = words[0].strip("\"'")
        if FIRST.search(first) or (first.lower().endswith("cmake") and "--build" in words[1:3]):
            out.append(run)
    return out


def norm(path):
    p = path.strip("\"'").replace("\\", "/").rstrip("/")
    m = re.match(r"^/([a-zA-Z])/(.*)$", p)
    if m:
        p = m.group(1) + ":/" + m.group(2)
    return p.lower()


def git(tree, *args):
    r = subprocess.run(["git", "-C", tree, *args], capture_output=True, text=True, timeout=20)
    return r.returncode, r.stdout.strip()


def ledger():
    rows = []
    try:
        with open(LEDGER, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line:
                    rows.append(json.loads(line))
    except (OSError, ValueError):
        pass
    return rows


def state_of(row):
    """'running' | 'failed' | 'ok' | 'unknown' for the build a ledger row started."""
    log = row.get("log", "")
    try:
        with open(log + ".rc", encoding="utf-8") as f:
            return "ok" if f.read().strip() == "0" else "failed"
    except OSError as e:
        # A lost ledger row makes agent_guard count hand-ins against an older build and lock packages (observer 12-01).
        print(f"[build_gate] the build ledger {LEDGER} was not written: {e}", file=sys.stderr)
    try:
        if time.time() - os.path.getmtime(log) < RUNNING_SECONDS:
            return "running"
    except OSError as e:
        # A lost ledger row makes agent_guard count hand-ins against an older build and lock packages (observer 12-01).
        print(f"[build_gate] the build ledger {LEDGER} was not written: {e}", file=sys.stderr)
    return "unknown"


def load_pipeline():
    import pipeline
    return pipeline.load()


def agents_refusal(s, self_id=None):
    """SPEND_RULES 11-27: a build runs alone on the machine - never beside working agents (the lander's own run aside)."""
    import pipeline
    live = [r.get("code", a) for a, r in pipeline.live_runs(s).items() if a != self_id and r.get("type") != "lander"]
    if live:
        return (f"[build_gate] идут агенты ({', '.join(sorted(live))}): сборка только одна на машине, без агентов "
                "(SPEND_RULES, PC RAM). Дождись их сдачи.")
    return None


def main():
    data = json.load(sys.stdin)
    if data.get("tool_name") not in ("Bash", "PowerShell"):
        sys.exit(0)
    cmd = (data.get("tool_input") or {}).get("command", "")
    builds = build_segments(cmd)
    if not builds:
        sys.exit(0)  # the command reads, lists or mentions a build; it runs none
    entry = next((m for m in (ENTRY.search("bash " + b) for b in builds) if m), None)
    form = f"bash {LAND_TREE}/.claude/tools/build_land.sh {LAND_TREE} C:/aftmp/build_<name>.log [scn]"
    if data.get("agent_id") and (data.get("agent_type") or "").lower() != "lander":  # owner 11-27: the lander builds
        emit("deny", "[build_gate] агенты не собирают (LEAD_PROTOCOL «Сборка»): код + push, сборку делает лид "
                     "одной сборкой пачки.")
    busy = agents_refusal(load_pipeline(), data.get("agent_id"))
    if busy:
        emit("deny", busy)
    if not entry:
        emit("deny", "[build_gate] сборка только одной командой: " + form + " (LEAD_PROTOCOL «Сборка»).")
    tree, log = norm(entry.group(1)), entry.group(2).strip("\"'")
    if tree != norm(LAND_TREE) and not tree.lower().startswith(norm(LAND_PREFIX).lower()):
        emit("deny", f"[build_gate] собирается только дерево пачки {LAND_TREE} или {LAND_PREFIX}*: ветки агентов сливаются в него, "
                     "сборка одна на пачку (LEAD_PROTOCOL «Сборка»).")
    rows = ledger()
    today = time.strftime("%Y-%m-%d")
    today_rows = [r for r in rows if r.get("day") == today]
    running = [r for r in rows[-6:] if state_of(r) == "running"]
    same = next((r for r in running if norm(r.get("tree", "")) == tree), None)
    if same:
        emit("deny", f"[build_gate] в дереве {tree} сборка уже идёт (лог {same.get('log', '')}); одна сборка на дерево.")
    if len(running) >= MAX_PARALLEL:
        emit("deny", f"[build_gate] идут {len(running)} сборки ("
                     f"{', '.join(r.get('tree', '') + ' -> ' + r.get('log', '') for r in running)}); "
                     f"предел limits.BUILD_MAX_PARALLEL = {MAX_PARALLEL}.")
    rc, head = git(tree, "rev-parse", "HEAD")
    if rc != 0:
        emit("deny", f"[build_gate] не прочитан HEAD {tree}.")
    prev = next((r for r in reversed(rows) if norm(r.get("tree", "")) == tree), None)
    why_m = WHY.search(cmd)
    why = why_m.group(1).strip("\"'") if why_m else ""
    reason = ""
    if prev is None:
        reason = "первая сборка дерева"
    else:
        st = state_of(prev)
        if st in ("failed", "unknown"):
            reason = f"прошлая сборка {st}: цикл исправления"
        else:
            rc, anc = git(tree, "merge-base", "--is-ancestor", prev["head"], head)
            merges = 0
            if rc == 0:
                _, n = git(tree, "rev-list", "--merges", "--count", f"{prev['head']}..{head}")
                merges = int(n or 0)
            if rc != 0:
                reason = "HEAD не потомок прошлой сборки"
            elif merges >= MIN_MERGES:
                reason = f"влито {merges} веток с прошлой сборки"
            elif why:
                used = sum(1 for r in today_rows if r.get("why"))
                if used >= WHY_PER_DAY:
                    emit("deny", f"[build_gate] BUILD_WHY уже {used} раз за {today} (предел {WHY_PER_DAY}). "
                                 "Слей ещё ветки пачки и собери их вместе.")
                reason = "BUILD_WHY: " + why
            else:
                emit("deny", f"[build_gate] с прошлой удачной сборки ({prev['head'][:9]}) влито {merges} веток; "
                             f"нужно >= {MIN_MERGES}. Сначала весь код пачки, потом одна сборка. Исключение — "
                             f"BUILD_WHY=\"<причина>\" перед командой (не больше {WHY_PER_DAY} в день).")
    try:
        os.makedirs(os.path.dirname(LEDGER), exist_ok=True)
        with open(LEDGER, "a", encoding="utf-8") as f:
            f.write(json.dumps({"t": time.time(), "day": today, "tree": tree, "head": head, "log": log,
                                "why": why, "reason": reason}, ensure_ascii=False) + "\n")
    except OSError as e:
        # A lost ledger row makes agent_guard count hand-ins against an older build and lock packages (observer 12-01).
        print(f"[build_gate] the build ledger {LEDGER} was not written: {e}", file=sys.stderr)
    emit("allow", f"[build_gate] сборка #{len(today_rows) + 1} за {today}: {reason}.")


if __name__ == "__main__":
    main()
