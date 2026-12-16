#!/usr/bin/env python3
"""safety_guard — the only refusing hook on tool calls (owner 12-16: the wrapper is cut to the machine's and the
repo's protections; the process rules it replaced are in git history, agent_guard.py before this commit).

It refuses only what breaks the machine or the repo:
  1. a GPU program, a build, a capture or the ratchet started outside Oasis (one GPU program at a time; the PC fell
     9 times with two), and a build asked by an agent;
  2. a push of int/* (a batch branch stays local);
  3. a kill by image name (it kills the owner's own processes too);
  4. a commit carrying assets, generated projects, frames or autosaves;
  5. `sed -i` on a CRLF file (it rewrites every line ending);
  6. an agent on sonnet, or any launch while the worktree disk is nearly full.

  python safety_guard.py --self-check   replays one bad call per rule; prints what no longer bites
"""
import json
import os
import re
import shlex
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import limits  # noqa: E402
from guard_shell import command_words, direct_entry_refusal, oasis_agent_refusal, target_tree  # noqa: E402

GIT_PUSH = re.compile(r"\bgit\b[^;&|\n]*\bpush\b([^;&|\n]*)")
GIT_COMMIT = re.compile(r"\bgit\b[^;&|\n]*\bcommit\b")
KILL_BY_NAME = re.compile(r"\btaskkill\b[^;&|\n]*/IM\b|\bStop-Process\b[^;&|\n]*-Name\b|\b(pkill|killall)\b", re.I)
FORBIDDEN = re.compile(r"^Editor/Resources/Assets/|\.vcxproj(\.\w+)?$|(^|/)Autosave/|(^|/)frames?/|"
                       r"\.(png|jpe?g|bmp|exr|mp4|webm)$|^ThirdParty/[^/]+/(?!CMakeLists\.txt$)[^/]*(Build|Bin|out)/|"
                       r"^Editor/Resources/Shaders/Generated/SurfaceLayers\.glslh$", re.I)


def staged(cmd, cwd):
    tree = target_tree(cmd, cwd)
    run = lambda *a: subprocess.run(["git", "-C", tree, *a], capture_output=True, text=True).stdout.split("\n")
    files = run("diff", "--name-only", "--cached")
    if re.search(r"\bcommit\b[^;&|\n]*\s-[A-Za-z]*a", cmd):
        files += run("diff", "--name-only")
    return [f for f in files if f]


def bash_refusal(cmd, data):
    agent = bool(data.get("agent_id"))
    why = direct_entry_refusal(cmd, data) or (oasis_agent_refusal(cmd) if agent else None)
    if why:
        return why
    m = GIT_PUSH.search(cmd)
    if m and re.search(r"(?:^|[\s:])int/", m.group(1)):
        return "int/* — локальная ветка пачки, на origin не пушится: в dev её сажает scripts/Dev/land_dev.sh."
    if KILL_BY_NAME.search(cmd):
        return "Процесс убивается только по PID (taskkill /PID <pid> /F): по имени гибнут и чужие процессы."
    if GIT_COMMIT.search(cmd):
        bad = [f for f in staged(cmd, data.get("cwd") or ".") if FORBIDDEN.search(f)]
        if bad:
            return ("В коммите файлы, которые не коммитятся (ассеты, *.vcxproj, кадры, автосохранения, ThirdParty-сборки, "
                    f"SurfaceLayers.glslh): {', '.join(bad[:5])}. git restore --staged <файл>.")
    for words in command_words(cmd):
        if os.path.basename(words[0]) == "sed" and any(w.startswith("-i") for w in words[1:]):
            for w in words[1:]:
                path = os.path.join(data.get("cwd") or ".", w) if not os.path.isabs(w) else w
                try:
                    if os.path.isfile(path) and b"\r\n" in open(path, "rb").read(65536):
                        return f"sed -i на CRLF-файле {w} переписывает все концы строк: правка через Edit."
                except OSError:
                    pass
    return None


def free_gb():
    try:
        return shutil.disk_usage(limits.WORKTREE_ROOT).free / 1024 ** 3
    except OSError:
        return float(limits.MIN_FREE_DISK_GB)


def agent_refusal(tin, disk_gb=None):
    if str(tin.get("model") or "").lower().startswith("sonnet"):
        return "Агенты — только opus или fable (владелец: никогда sonnet)."
    gb = free_gb() if disk_gb is None else disk_gb
    if gb < limits.MIN_FREE_DISK_GB:
        return f"На диске деревьев свободно {gb:.1f} ГБ < limits.MIN_FREE_DISK_GB ({limits.MIN_FREE_DISK_GB}): сначала место."
    return None


def decide(data, disk_gb=None):
    tool, tin = data.get("tool_name") or "", data.get("tool_input") or {}
    if tool in ("Bash", "PowerShell"):
        return bash_refusal(str(tin.get("command") or ""), data)
    if tool == "Agent":
        return agent_refusal(tin, disk_gb)
    return None


def self_check():
    bash = lambda c, **kw: dict({"tool_name": "Bash", "tool_input": {"command": c}, "cwd": limits.REPO}, **kw)
    bad = {
        "scenario outside Oasis": bash("python .claude/tools/play_scenario.py S:/wt/X S:/wt/X/Scenarios/A.scn"),
        "build outside Oasis": bash("bash .claude/tools/build_land.sh S:/wt/X S:/aftmp/b.log"),
        "capture outside Oasis": bash("\"$NG/ngfx-capture.exe\" --exe Editor.exe"),
        "agent builds through Oasis": bash("python scripts/Dev/oasis.py build S:/wt/X", agent_id="w"),
        "push of int/*": bash("git push origin int/GRASS-T0"),
        "kill by image name": bash("taskkill /IM Editor.exe /F"),
        "sonnet agent": {"tool_name": "Agent", "tool_input": {"model": "sonnet", "prompt": "x"}},
    }
    failed = [name for name, data in bad.items() if not decide(data, disk_gb=999)]
    if not decide({"tool_name": "Agent", "tool_input": {"prompt": "x"}}, disk_gb=0):
        failed.append("launch on a full disk")
    if decide({"tool_name": "Bash", "tool_input": {"command": "python scripts/Dev/oasis.py run S:/wt/X a.scn"}}):
        failed.append("REFUSED a legal call: a scenario through Oasis")
    if decide(bash("python scripts/Dev/oasis.py run S:/wt/X a.scn", agent_id="w"), disk_gb=999):
        failed.append("REFUSED a legal call: an agent's scenario through Oasis")
    if not FORBIDDEN.search("Editor/Resources/Assets/x.dds") or FORBIDDEN.search("Desert/Desert/Render/A.cpp"):
        failed.append("commit filter")
    return failed


def main():
    if "--self-check" in sys.argv:
        failed = self_check()
        print("[safety_guard] self-check OK" if not failed else f"[safety_guard] SELF-CHECK FAILED: {'; '.join(failed)}")
        sys.exit(1 if failed else 0)
    try:
        data = json.load(sys.stdin)
    except ValueError:
        sys.exit(0)
    why = decide(data)
    if why:
        sys.stdout.write(json.dumps({"hookSpecificOutput": {"hookEventName": "PreToolUse", "permissionDecision": "deny",
                                                            "permissionDecisionReason": "[safety_guard] " + why}},
                                    ensure_ascii=False))
    sys.exit(0)


if __name__ == "__main__":
    main()
