#!/usr/bin/env python3
"""studio_panel.hooks - a panel job passes the same guards as the lead's own Bash call (design STUDIO-PANEL, D5).

Before a job starts, every PreToolUse hook of .claude/settings.json whose matcher takes `Bash` is run as Claude Code
runs it - its command line through bash, CLAUDE_PROJECT_DIR set, the payload (api.hook_payload: the job's one shell
line plus the `panel_job` key) on stdin - the pattern of land_batch.py's gate(). A `permissionDecision: deny`, an
`ask` (a job has nobody to ask), a legacy `decision: block`, `continue: false`, exit code 2, any other failing exit
code or an answer that is not JSON refuses the job with the hook's own reason; nothing is let through unjudged.
"""
import json
import os
import re
import subprocess

import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # the panel's modules import each other flat
import api  # noqa: E402

SETTINGS = api.REPO + "/.claude/settings.json"
HOOK_TIMEOUT_S = 60  # Claude Code's own default for a command hook without a `timeout`
_SCRIPT = re.compile(r"([\w.-]+\.(?:py|sh))\b")


def bash_hooks():
    """The command hooks Claude Code runs before a Bash call, in settings order."""
    with open(SETTINGS, encoding="utf-8") as f:
        cfg = json.load(f)
    out = []
    for entry in cfg.get("hooks", {}).get("PreToolUse", []):
        matcher = entry.get("matcher", "")
        if matcher in ("", "*") or re.fullmatch(matcher, "Bash"):
            out += [h for h in entry.get("hooks", []) if h.get("type") == "command"]
    return out


def hook_name(command):
    m = _SCRIPT.search(command)
    return m.group(1) if m else command.strip()[:60]


def judge(proc):
    """(None, context) when the hook allows, else (reason, "")."""
    err = (proc.stderr or "").strip()
    if proc.returncode == 2:
        return err or "exit code 2 without a reason", ""
    if proc.returncode != 0:
        return f"the hook failed (rc {proc.returncode}): {err[-300:]}", ""
    text = (proc.stdout or "").strip()
    if not text:
        return None, ""
    try:
        out = json.loads(text)
    except ValueError:
        return f"the hook answered no JSON: {text[:200]}", ""
    if not isinstance(out, dict):
        return f"the hook answered no JSON object: {text[:200]}", ""
    if out.get("continue") is False:
        return out.get("stopReason") or "continue: false", ""
    if out.get("decision") == "block":
        return out.get("reason") or "decision: block", ""
    spec = out.get("hookSpecificOutput") or {}
    decision = spec.get("permissionDecision")
    if decision == "deny":
        return spec.get("permissionDecisionReason") or "deny without a reason", ""
    if decision == "ask":
        return "the hook asks the user, and a panel job has nobody to ask: " + (
            spec.get("permissionDecisionReason") or ""), ""
    return None, spec.get("additionalContext") or ""


def run_chain(shell, job_id, cwd):
    """Runs the chain on the job's shell line. Returns (reason | None, lines for out.log): the first line is always
    `hooks: <name> allow, <name> deny` - every hook asked, in order, up to the first that refused."""
    hooks = bash_hooks()
    if not hooks:
        reason = f"no PreToolUse hook takes Bash in {SETTINGS}: a panel job never runs unjudged"
        return reason, [f"hooks: none - {reason}"]
    payload = json.dumps(api.hook_payload(shell, job_id, cwd), ensure_ascii=False)
    env = dict(os.environ, CLAUDE_PROJECT_DIR=api.REPO)
    said, notes = [], []
    for hook in hooks:
        name = hook_name(hook["command"])
        try:
            proc = subprocess.run(["bash", "-c", hook["command"]], input=payload, capture_output=True, text=True,
                                  encoding="utf-8", errors="replace", env=env, cwd=cwd,
                                  timeout=hook.get("timeout", HOOK_TIMEOUT_S))
            reason, context = judge(proc)
        except subprocess.TimeoutExpired:
            reason, context = f"no answer within {hook.get('timeout', HOOK_TIMEOUT_S)} s", ""
        except OSError as e:
            reason, context = f"cannot run `{hook['command']}`: {e}", ""
        if reason:
            said.append(f"{name} deny")
            return f"{name}: {reason}", [f"hooks: {', '.join(said)}", f"hooks: {name} refused: {reason}"]
        said.append(f"{name} allow")
        if context:
            notes.append(f"hooks: {name} says: {context}")
    return None, [f"hooks: {', '.join(said)}"] + notes
