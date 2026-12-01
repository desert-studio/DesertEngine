#!/usr/bin/env python3
"""Stop hook: when the lead's context passes THRESHOLD, type `/compact` into this session's Terminal tab.

Owner 11-24 (2): 150k was too late; THRESHOLD 130k (a fresh compact already starts at ~75k) and the trigger goes out
together with lead_watch's «/COMPACT» reminder: lead_watch touches auto_compact.now when it shows the reminder, and
this hook then types /compact at the end of that turn regardless of THRESHOLD and COOLDOWN.
`python3 auto_compact.py --now` sets the same flag by hand.
Owner 11-24 (3): «clear тоже делай ты… мониторь сам что и когда запустить». `--clear` sets auto_compact.clear: at the end of
the turn the hook types /clear instead (the lead decides: task boundary, slots full, handover written). After either
command the hook types a continuation prompt once the command has finished, so the lead resumes without the owner.
Owner 11-24 (4): leftover text in the prompt box went out as /compact's arguments; every typing first empties the box
(Ctrl+E, Ctrl+U, Backspace per line, CLEAR_LINES lines).

Owner 11-24: autoCompactWindow 100k thrashed; window back to 200k, and /compact must come without the owner.
Claude cannot run a slash command itself, so this hook finds the Terminal.app tab whose tty is this claude
process's tty and types the command there (synthetic input is allowed, owner 09-30). It fires at most once per
COOLDOWN seconds and only after the turn has ended (Stop), a few seconds later so the prompt is idle.
Log: limits.STUDIO_HOME/auto_compact.log.  Off switch: touch <that folder>/auto_compact.off
Windows: console_type.py writes into the input buffer of the claude.exe console (no focus needed, unlike SendKeys).
Owner 11-27: both machines type /compact, /clear and the continue prompt themselves; the lead tells the owner one line.
/clear only when the lead asked for it with --clear, after writing the handover (LEAD_PROTOCOL «Контекст лида»).
Owner 12-01: a /clear typed right after an answer took the answer off the screen. Nothing is typed while the last
text the lead wrote in the turn is longer than limits.SILENT_TEXT_MAX (an answer the owner is reading); the flags stay,
so the command goes out at the end of the next turn that ends silent.
"""
import json, os, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import limits
import silence_guard  # text_of / is_tool_result: one reading of a transcript row's content

THRESHOLD = 130_000
COOLDOWN = 900
DELAY = 6
IDLE_S = 5      # transcript quiet this long = no turn running
CONFIRM_S = 20  # a slash command that has not run by then gets another Enter
RETRIES = 6
CLEAR_LINES = 8
HOME = limits.STUDIO_HOME
os.makedirs(HOME, exist_ok=True)
STAMP = os.path.join(HOME, "auto_compact.stamp")
LOG = os.path.join(HOME, "auto_compact.log")
NOW = os.path.join(HOME, "auto_compact.now")
CLEAR = os.path.join(HOME, "auto_compact.clear")
RESUME = {"/compact": "continue (auto after /compact): pick up the work where it stopped",
          "/clear": "continue (auto after /clear): the studio digest above is the state; accept hand-ins, then fill the agent slots"}


def log(msg):
    with open(LOG, "a") as f:
        f.write(time.strftime("%m-%d %H:%M:%S ") + msg + "\n")


def tail_rows(path):
    """The lead's own rows of the transcript's last 2 MB, newest first (agents' sidechain rows are skipped)."""
    with open(path, "rb") as f:
        f.seek(0, 2)
        f.seek(max(0, f.tell() - 2_000_000))
        lines = f.read().decode("utf-8", "replace").splitlines()
    for line in reversed(lines):
        try:
            rec = json.loads(line)
        except ValueError:
            continue
        if isinstance(rec, dict) and not rec.get("isSidechain"):
            yield rec


def last_lead_text(path):
    """The last text the lead wrote in the turn that just ended, '' when the turn wrote none."""
    for rec in tail_rows(path):
        content = (rec.get("message") or {}).get("content")
        if rec.get("type") == "assistant":
            text = silence_guard.text_of(content).strip()
            if text:
                return text
        elif rec.get("type") == "user" and not silence_guard.is_tool_result(content) and silence_guard.text_of(content).strip():
            break  # the message that started the turn: older text belongs to an earlier turn
    return ""


def context_tokens(path):
    # The last assistant message's usage = what the next request re-reads.
    for rec in tail_rows(path):
        u = (rec.get("message") or {}).get("usage")
        if rec.get("type") == "assistant" and u:
            return u.get("input_tokens", 0) + u.get("cache_read_input_tokens", 0) + u.get("cache_creation_input_tokens", 0)
    return 0


def claude_tty():
    if sys.platform == "win32":
        import console_type
        pid = console_type.ancestor(os.getpid(), "claude.exe")
        return str(pid) if pid else None
    pid = os.getppid()
    for _ in range(6):
        out = subprocess.run(["ps", "-o", "ppid=,tty=,comm=", "-p", str(pid)], capture_output=True, text=True).stdout.split(None, 2)
        if len(out) < 3:
            return None
        ppid, tty, comm = out
        if os.path.basename(comm.strip()) == "claude" and tty not in ("??", "-"):
            return "/dev/" + tty
        pid = int(ppid)
    return None


def type_into(tty, text, enters, wipe=True):
    """Select the Terminal tab on @p tty, type @p text and press Enter @p enters times (@p wipe: empty the box first)."""
    if sys.platform == "win32":
        import console_type
        try:
            console_type.type_into(int(tty), text, enters, CLEAR_LINES if wipe else 0)
            log(f"{text[:40]!r}: typed into pid {tty}")
        except OSError as e:
            log(f"{text[:40]!r}: {e}")
        return
    keys = "\n".join(['        delay 0.7\n        tell application "System Events" to key code 36'] * enters)
    # Empty the prompt box first: whatever is left there would be sent together with @p text.
    wipe = "\n".join(['        tell application "System Events"\n'
                      '          key code 14 using control down\n'
                      '          key code 32 using control down\n'
                      '          key code 51\n'
                      '        end tell'] * CLEAR_LINES)
    script = f'''
tell application "Terminal"
  repeat with w in windows
    repeat with t in tabs of w
      if tty of t is "{tty}" then
        set selected of t to true
        set index of w to 1
        activate
        delay 0.5
{wipe}
        delay 0.2
        -- Owner 11-26: `keystroke` types through the active layout, so with Russian on "/compact" arrived as
        -- "/ффффффф" and every garbled prompt started another lead turn. Paste by key code instead.
        set the clipboard to "{text}"
        delay 0.1
        tell application "System Events" to key code 9 using command down
{keys}
        return "typed"
      end if
    end repeat
  end repeat
end tell
return "tab not found"
'''
    out = subprocess.run(["osascript", "-e", script], capture_output=True, text=True)
    log(f"{text[:40]!r}: {(out.stdout or out.stderr).strip()}")


def compactions(path):
    try:
        with open(path, "rb") as f:
            return f.read().count(b'"compact_boundary"')
    except OSError:
        return 0


def quiet_for(path, seconds):
    """The transcript has not grown for @p seconds: no turn is running, the prompt box accepts a slash command."""
    try:
        return time.time() - os.path.getmtime(path) >= seconds
    except OSError:
        return True


def wait_quiet(path, deadline):
    while not quiet_for(path, IDLE_S) and time.time() < deadline:
        time.sleep(1)
    return quiet_for(path, IDLE_S)


def cleared(path, since):
    """/clear ran: a newer transcript appeared beside @p path."""
    d = os.path.dirname(path)
    try:
        return any(n.endswith(".jsonl") and os.path.join(d, n) != path and os.path.getmtime(os.path.join(d, n)) > since
                   for n in os.listdir(d))
    except OSError:
        return False


def worker(tty, cmd, transcript):
    """Type @p cmd when the session is idle, re-press Enter until it has run, then type the continue prompt.

    Owner 11-28: «/compact написал, но не отправил». A background agent's notification starts a new turn within DELAY
    of Stop; a slash command typed into a busy session stays in the box and Enter does not submit it. So the typing
    waits for a quiet transcript, and the command is confirmed (compact_boundary / a new transcript) or Enter is
    pressed again on the next quiet moment, up to RETRIES times."""
    before, start = compactions(transcript), time.time()
    deadline = start + 900
    time.sleep(DELAY)
    wait_quiet(transcript, deadline)
    # Two Enters: the first may only accept the slash-command completion; on an empty prompt the second does nothing.
    type_into(tty, cmd, 2)
    done = (lambda: compactions(transcript) > before) if cmd == "/compact" else (lambda: cleared(transcript, start))
    for attempt in range(RETRIES):
        t = time.time() + CONFIRM_S
        while not done() and time.time() < t:
            time.sleep(2)
        if done():
            break
        if not wait_quiet(transcript, deadline):
            break
        type_into(tty, "", 1, wipe=False)
        log(f"{cmd}: not run yet, Enter again ({attempt + 1}/{RETRIES})")
    if cmd == "/compact":
        while not done() and time.time() < deadline:
            time.sleep(3)
    if not done():
        log(f"{cmd} did not run within 15 min: continue prompt not typed")
        return
    time.sleep(4)
    type_into(tty, RESUME[cmd], 2)


def at_boundary():
    """No run in flight, no hand-in waiting, no build running: nothing a /clear could lose."""
    try:
        import pipeline as P
        p = P.load()
        if sys.platform == "win32":  # read-only process listing: a running build means ninja or MSBuild is alive
            out = subprocess.run(["tasklist", "/NH"], capture_output=True, text=True, errors="replace").stdout.lower()
            building = "ninja.exe" in out or "msbuild.exe" in out
        else:
            building = subprocess.run(["pgrep", "-f", "build_land.sh"], capture_output=True).returncode == 0
        return not P.live_runs(p) and not P.unaccepted(p) and not building
    except Exception:
        return False


def main():
    if "--type" in sys.argv:
        k = sys.argv.index("--type")
        worker(*sys.argv[k + 1:k + 4])
        return
    if "--now" in sys.argv or "--clear" in sys.argv:
        open(CLEAR if "--clear" in sys.argv else NOW, "w").close()
        return
    if os.path.exists(os.path.join(HOME, "auto_compact.off")):
        return
    if sys.platform not in ("darwin", "win32"):
        return
    data = json.load(sys.stdin)
    if data.get("stop_hook_active"):
        return
    ctx = context_tokens(data.get("transcript_path", ""))
    clear = os.path.exists(CLEAR)
    if not clear and ctx >= limits.CLEAR_AT and at_boundary():
        clear = True  # owner 11-27: /clear at the batch boundary (state on disk), /compact only mid-batch at THRESHOLD
    forced = clear or os.path.exists(NOW)
    cmd = "/clear" if clear else "/compact"
    if not forced:
        if ctx < THRESHOLD:
            return
        try:
            if time.time() - os.path.getmtime(STAMP) < COOLDOWN:
                return
        except OSError:
            pass
    said = len(last_lead_text(data.get("transcript_path", "")))
    if said > limits.SILENT_TEXT_MAX:
        # stamp and flags untouched: the Stop of the next turn that ends silent types it
        log(f"context {ctx//1000}k: {cmd} held back, the turn ended with {said} characters of text (an answer on screen)")
        return
    tty = claude_tty()
    if not tty:
        log(f"context {ctx//1000}k but no claude tty found")
        return
    open(STAMP, "w").close()
    for flag in (NOW, CLEAR):
        if os.path.exists(flag):
            os.remove(flag)
    # Detached worker: the hook must return at once, the typing happens after the turn has ended.
    subprocess.Popen([sys.executable, os.path.abspath(__file__), "--type", tty, cmd, data.get("transcript_path", "")],
                     start_new_session=True, creationflags=0x208 if sys.platform == "win32" else 0,  # detached, own group
                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    why = "by the lead's flag" if forced else f">= {THRESHOLD//1000}k"
    log(f"context {ctx//1000}k {why}: {cmd} scheduled into {tty}")


if __name__ == "__main__":
    try:
        main()
    except Exception as e:  # a hook must never block the session
        log(f"error: {e!r}")
