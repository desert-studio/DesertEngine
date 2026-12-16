#!/usr/bin/env python3
"""guard_shell — shell rules of agent_guard: git (push, dev merges, commits of .claude), the lead's own waste
(timeout around tree-writing git, whole diffs, huge output), routine steps through their scripts/Dev script, and
the editor only through play_scenario."""
import os
import re
import shlex
import time

import limits
import pipeline as P

GIT_COMMIT = re.compile(r"\bgit\b[^;&|]*\bcommit\b")
WIP_COMMIT = re.compile(r"\bgit\b[^;&|]*\bcommit\b[^;&|]*(-m\s*[\"']wip|-F\s*-\s*<<-?\s*[\"']?\w+[\"']?\s*\n\s*wip)", re.I)
GIT_PUSH = re.compile(r"\bgit\b[^;&|]*\bpush\b([^;&|]*)")
DEV_MERGE = re.compile(r"\bgit\b[^;&|]*\b(merge|pull)\b(?!-)[^;&|]*(\borigin/dev\b|\borigin\s+dev\b|(?<![/\w])dev\b)")
MIGRATOR_RUN = re.compile(r"Bin/(Debug|Release)/SceneMigrator\b")
TEST_LOOP = re.compile(r"RunTests\.sh|run_tests\.bat|for\s+\w+\s+in\s+[^;]*Bin/Tests/")
EDITOR_RUN = re.compile(r"Bin/(Debug|Release)/(Editor|Runtime)\b")
GIT_TREE_WRITE = re.compile(r"\btimeout\s+(?:-\S+\s+)*\d+\w?\s+git\s+(?:-C\s+\S+\s+)?"
                            r"(?:merge(?!-tree|-base)|rebase|checkout|switch|reset|stash|cherry-pick|am)\b")
GIT_TEXT = re.compile(r"\bgit\s+(?:-C\s+\S+\s+)?(?:diff|show|log\s+-p)\b")
CAPPED = re.compile(r"--(?:short)?stat|--name-only|--name-status|--numstat|--raw|--quiet|\|\s*(?:wc|grep|head|tail)\b|"
                    r">\s*[\w/$\"']|\s-s\b")


GPU_INSTRUMENT_RUN = re.compile(r"ngfx-capture(\.exe)?[\"']?$|ngfx\.py$")
GPU_PROGRAMS = ("Runtime.exe", "Editor.exe", "ngfx-capture.exe", "ngfx-ui.exe", "ngfx-replay.exe")


def process_names():
    """{pid: image name} of every process now, through Toolhelp32Snapshot (tasklist took 284 ms a call, 12-15)."""
    import ctypes
    from ctypes import wintypes

    class Entry(ctypes.Structure):
        _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD), ("th32ProcessID", wintypes.DWORD),
                    ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", wintypes.DWORD),
                    ("cntThreads", wintypes.DWORD), ("th32ParentProcessID", wintypes.DWORD),
                    ("pcPriClassBase", ctypes.c_long), ("dwFlags", wintypes.DWORD), ("szExeFile", ctypes.c_wchar * 260)]

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    snap = k32.CreateToolhelp32Snapshot(0x2, 0)  # TH32CS_SNAPPROCESS
    if snap in (None, wintypes.HANDLE(-1).value):
        raise OSError(ctypes.get_last_error(), "CreateToolhelp32Snapshot failed")
    names, e = {}, Entry()
    e.dwSize = ctypes.sizeof(Entry)
    try:
        ok = k32.Process32FirstW(snap, ctypes.byref(e))
        while ok:
            names[e.th32ProcessID] = e.szExeFile
            ok = k32.Process32NextW(snap, ctypes.byref(e))
    finally:
        k32.CloseHandle(snap)
    return names


def gpu_programs_running():
    """The GPU programs alive now; overridden by the self-check."""
    if os.name != "nt":
        return []
    alive = {n.lower() for n in process_names().values()}
    return [n for n in GPU_PROGRAMS if n.lower() in alive]


def gpu_instrument_refusal(cmd):
    """AUDIT-3 #12 (skill desert-engine-debuggers): an instrument runs alone - a capture or a capture replay is not
    started beside a live editor, Runtime or another capture. Only a segment that EXECUTES the tool counts."""
    cmd = re.sub(r"<<-?\s*['\"]?(\w+)['\"]?.*?\n\1\b", "", cmd, flags=re.S)  # a heredoc body is text, not a command
    for segment in re.split(r"[;&|\n]+|\$\(|`", cmd):
        words = segment.strip().split()
        while words and (re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", words[0]) or words[0] in ("exec", "time", "nohup", "env")):
            words = words[1:]
        if words and words[0] in ("python", "python3", "py") and len(words) > 1:
            words = words[1:]
        if words and GPU_INSTRUMENT_RUN.search(words[0].strip("\"'")):
            live = gpu_programs_running()
            if live:
                return (f"прибор GPU запускается один, а сейчас живы: {', '.join(live)} (навык desert-engine-debuggers): "
                        "дождись их конца или закрой их по PID.")
    return None


PANEL_JOB_KEY = "panel_job"  # scripts/Dev/studio_panel/api.py PANEL_JOB_KEY: the payload key only the Oasis server adds
DIRECT_ENTRIES = (  # (program pattern, first-argument pattern or None, the oasis.py subcommand that replaces it)
    (re.compile(r"play_scenario\.py$"), None, "run TREE SCN"),
    (re.compile(r"build_land\.sh$"), None, "build TREE --why ..."),
    (re.compile(r"ngfx-capture(\.exe)?$"), None, "capture TREE SCN --frame N"),
    (re.compile(r"ngfx\.py$"), re.compile(r"^(passdiff|passes|call)$"), "passdiff ..."),
    (re.compile(r"ngfx-ui(\.exe)?$"), None, "open CAPTURE"),
    (re.compile(r"studio\.py$"), re.compile(r"^ratchet$"), "ratchet TREE"),
)


def command_words(cmd):
    """The words of every shell segment that EXECUTES something: env assignments, exec/time/nohup/env and an
    interpreter (python, bash, sh) are peeled off, so words[0] is the program and words[1:] its arguments."""
    cmd = re.sub(r"<<-?\s*['\"]?(\w+)['\"]?.*?\n\1\b", "", cmd, flags=re.S)  # a heredoc body is text, not a command
    for segment in re.split(r"[;&|\n]+|\$\(|`", cmd):
        try:
            words = shlex.split(segment, posix=True)
        except ValueError:
            words = segment.strip().split()
        while words and (re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", words[0]) or words[0] in ("exec", "time", "nohup", "env", "command")):
            words = words[1:]
        if words and os.path.basename(words[0]) in ("python", "python3", "py", "python.exe", "bash", "sh") and len(words) > 1:
            words = [w for w in words[1:] if w not in ("-u", "-I")]
        if words:
            yield [w.replace("\\", "/") for w in words]


def direct_entry_refusal(cmd, payload):
    """STUDIO-PANEL D6 (owner 12-15: one source of truth, no race): a scenario, a build, a capture, a passdiff, the
    Nsight UI and the ratchet start only as an Oasis job - the server queues them by class (one GPU program), runs the
    hooks with PANEL_JOB_KEY and records the job. A direct call from the lead or an agent is refused."""
    if (payload or {}).get(PANEL_JOB_KEY):
        return None
    for words in command_words(cmd):
        for prog, arg, sub in DIRECT_ENTRIES:
            if prog.search(words[0]) and (arg is None or (len(words) > 1 and arg.match(words[1]))):
                return (f"{os.path.basename(words[0])} напрямую не запускается: всё, что держит GPU или сборку, идёт через "
                        f"Oasis (очередь, один GPU, хуки, журнал) — python scripts/Dev/oasis.py {sub}.")
    return None


OASIS_AGENT_SUBS = ("run", "capture", "passdiff", "triage", "jobs", "log", "wait")  # design STUDIO-PANEL D6


def oasis_agent_refusal(cmd):
    """An agent may play, capture, compare and read jobs through Oasis; the build, the ratchet, the Nsight UI, cancel,
    resume and the server stay the lead's (agents never build, owner 11-25)."""
    for words in command_words(cmd):
        if words[0].endswith("oasis.py"):
            args = [w for w in words[1:]]
            sub = next((w for i, w in enumerate(args) if not w.startswith("-") and (i == 0 or args[i - 1] != "--agent")), "")
            if sub and sub not in OASIS_AGENT_SUBS:
                return (f"oasis.py {sub} — дело лида; агенту доступны: {', '.join(OASIS_AGENT_SUBS)} "
                        "(python scripts/Dev/oasis.py --agent <КОД> run TREE SCN).")
    return None


def lead_waste_refusal(cmd):
    """Owner 11-25: a merge cut by `timeout` left a half-written tree, and whole diffs were read into the lead."""
    if GIT_TREE_WRITE.search(cmd):
        return "`timeout` вокруг git, который пишет дерево, обрывает его на середине. Запусти без timeout, с run_in_background."
    why = gpu_instrument_refusal(cmd)
    if why:
        return why
    big = [int(n) for n in re.findall(r"\bhead\s+-c\s*(\d+)", cmd) if int(n) > limits.LEAD_OUTPUT_CAP]
    if big:
        return (f"вывод {big[0]} знаков в контекст лида (> limits.LEAD_OUTPUT_CAP = {limits.LEAD_OUTPUT_CAP}) перечитывается "
                "каждым следующим запросом. Выжимка скриптом или агент reviewer.")
    if any(GIT_TEXT.search(part) and not CAPPED.search(part) for part in re.split(r"&&|;|\n", cmd)):
        return "дифф целиком в контекст лида не читается: --stat, выжимка (| head -60) или агент reviewer."
    return None


def target_tree(cmd, cwd):
    """The tree a git command acts on: `git -C <dir>`, else the last `cd <dir>` before it, else the hook's cwd."""
    m = re.search(r"\bgit\s+-C\s+(\"[^\"]+\"|'[^']+'|\S+)", cmd)
    if m:
        return m.group(1).strip("\"'")
    cds = re.findall(r"(?:^|[;&|(]\s*)cd\s+(\"[^\"]+\"|'[^']+'|\S+)", cmd)
    return cds[-1].strip("\"'") if cds else (cwd or ".")


def push_refusal(cmd, cwd):
    """Trunk-based (owner 10-22): an int/* batch branch stays local; a task/* branch a day old and far behind dev is not pushed."""
    m = GIT_PUSH.search(cmd)
    if not m:
        return None
    args = m.group(1)
    if re.search(r"(?:^|[\s:])int/", args):
        return "int/* — локальная ветка пачки, на origin не пушится: в dev её вливает scripts/Dev/land_dev.sh."
    task = re.search(r"(?:^|[\s:])(task/[\w.\-]+)", args)
    if not task:
        return None
    tree = target_tree(cmd[:m.end()], cwd)
    rc, base = P.git(tree, "merge-base", limits.TRUNK, "HEAD")
    if rc or not base:
        return None
    try:
        born = int(P.git(tree, "log", "-1", "--format=%ct", base)[1] or 0)
        behind = int(P.git(tree, "rev-list", "--count", base + ".." + limits.TRUNK)[1] or 0)
    except ValueError:
        return None
    if born and time.time() - born > limits.STALE_BRANCH_H * 3600 and behind > limits.MAX_BEHIND:
        return (f"{task.group(1)} отрезана от dev {int((time.time() - born) / 3600)} ч назад и отстала на {behind} коммитов "
                "(ветка живёт день). Сначала scripts/Dev/merge_dev.sh, потом push.")
    return None


# ---- sub-agent rules ------------------------------------------------------------------------------------------------
def runs_editor(cmd):
    """True only when a shell segment EXECUTES the editor/runtime binary (not `cp Editor.exe`, not a path argument)."""
    for segment in re.split(r"[;&|\n]+|\$\(|`", cmd):
        words = segment.strip().split()
        while words and (re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", words[0]) or words[0] in ("exec", "time", "nohup", "env", "command")):
            words = words[1:]
        if words and words[0] in ("python", "python3", "py") and len(words) > 1 and "run_capped" in words[1]:
            continue
        if words and EDITOR_RUN.search(words[0].strip("\"'")):
            return True
    return False


def staged_claude_files(cmd, cwd):
    """True when the commit about to run would carry files under .claude/ (staged, or `-a` on modified ones)."""
    where = target_tree(cmd, cwd)
    _, staged = P.git(where, "diff", "--name-only", "--cached")
    if re.search(r"\bcommit\b[^;&|]*\s-[A-Za-z]*a", cmd):
        staged += "\n" + P.git(where, "diff", "--name-only")[1]
    return any(f.startswith(".claude/") for f in staged.split())


def script_rule(cmd, cwd):
    """A refusal text when a routine step bypasses its scripts/Dev script, else None."""
    tree = target_tree(cmd, cwd)
    has = lambda name: os.path.exists(os.path.join(tree, "scripts", "Dev", name))
    if GIT_PUSH.search(cmd) and "--delete" not in cmd and has("handoff_check.sh"):
        _, head = P.git(tree, "rev-parse", "HEAD")
        # A hand-in is any wip commit on the branch: review fixes after «wip: <CODE> код готов» push too
        # (7 engineers in 7 days lost a turn re-wording a fix commit, 12-16).
        subjects = "wip" if WIP_COMMIT.search(cmd) else P.git(tree, "log", "origin/dev..HEAD", "--format=%s")[1]
        if head and not any(s.lower().startswith("wip") for s in subjects.splitlines()) and not os.path.exists(os.path.join(tree, ".cache", "handoff", head + ".ok")):
            return ("Push без проверки: нет .cache/handoff/<HEAD>.ok. Сдача агента — коммит с темой «wip: <КОД> код готов» "
                    "(пушится без маркера, лид знает, что ветка ждёт сборки пачки).")
    if DEV_MERGE.search(cmd) and "merge_dev.sh" not in cmd and has("merge_dev.sh"):
        return "dev вливается только scripts/Dev/merge_dev.sh: он останавливается на конфликте и ловит расхождение .claude."
    if MIGRATOR_RUN.search(cmd) and "DESERT_MIGRATE_VIA_SCRIPT=1" not in cmd and "migrate.sh" not in cmd and has("migrate.sh"):
        return "SceneMigrator — только через scripts/Dev/migrate.sh [--write] <пути>: он отказывается от протухшего бинарника."
    if TEST_LOOP.search(cmd):
        return "Тесты выключены владельцем (CLAUDE.md «Build and run»): агент их не пишет и не гоняет."
    return None
