#!/usr/bin/env python3
"""guard_shell - the shell rules safety_guard.py applies and the list of GPU programs.

GPU programs and who runs now (gpu_hold.py, play_scenario.py, the Oasis panel); the direct entries that go through
the Oasis queue instead (direct_entry_refusal), the oasis.py subcommands an agent may call (oasis_agent_refusal), and
the tree a command works on (target_tree)."""
import os
import re
import shlex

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


PANEL_JOB_KEY = "panel_job"  # scripts/Dev/studio_panel/api.py PANEL_JOB_KEY: the payload key only the Oasis server adds
DIRECT_ENTRIES = (  # (program pattern, first-argument pattern or None, the oasis.py subcommand that replaces it)
    (re.compile(r"play_scenario\.py$"), None, "run TREE SCN"),
    (re.compile(r"build_land\.sh$"), None, "build TREE --why ..."),
    (re.compile(r"ngfx-capture(\.exe)?$"), None, "capture TREE SCN --frame N"),
    (re.compile(r"ngfx\.py$"), re.compile(r"^(passdiff|passes|call)$"), "passdiff ..."),
    (re.compile(r"ngfx-ui(\.exe)?$"), None, "open CAPTURE"),
    (re.compile(r"studio\.py$"), re.compile(r"^ratchet$"), "ratchet TREE"),
    (re.compile(r"route_burst\.py$"), None, "burst TREE OUT MODES"),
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


OASIS_AGENT_SUBS = ("run", "capture", "passdiff", "triage", "burst", "jobs", "log", "wait")  # design STUDIO-PANEL D6


def oasis_agent_refusal(cmd):
    """An agent may play, capture, compare and read jobs through Oasis; the build, the ratchet, the Nsight UI, cancel,
    resume and the server stay the lead's (agents never build, owner 11-25)."""
    for words in command_words(cmd):
        if words[0].endswith("oasis.py"):
            args = [w for w in words[1:] if not re.match(r"\d*[<>]", w)]  # `--help 2>&1`: a redirection is no command
            sub = next((w for i, w in enumerate(args) if not w.startswith("-") and (i == 0 or args[i - 1] != "--agent")), "")
            if sub and sub not in OASIS_AGENT_SUBS:
                return (f"oasis.py {sub} — дело лида; агенту доступны: {', '.join(OASIS_AGENT_SUBS)} "
                        "(python scripts/Dev/oasis.py --agent <КОД> run TREE SCN).")
    return None


def target_tree(cmd, cwd):
    """The tree a git command acts on: `git -C <dir>`, else the last `cd <dir>` before it, else the hook's cwd."""
    m = re.search(r"\bgit\s+-C\s+(\"[^\"]+\"|'[^']+'|\S+)", cmd)
    if m:
        return m.group(1).strip("\"'")
    cds = re.findall(r"(?:^|[;&|(]\s*)cd\s+(\"[^\"]+\"|'[^']+'|\S+)", cmd)
    return cds[-1].strip("\"'") if cds else (cwd or ".")

