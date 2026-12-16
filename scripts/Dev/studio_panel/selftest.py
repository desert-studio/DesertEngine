#!/usr/bin/env python3
"""selftest - the acceptance of the studio panel (STUDIO-PANEL, design «## Приёмка»): a wrapper feature has no editor
scenario, this script is its scenario. It runs on the built batch:

  python scripts/Dev/studio_panel/selftest.py [--code CODE]

1. A panel server on a temporary PANEL_HOME and port 0, in this process (server.make_server).
2. The machine's GPU lock (limits.GPU_LOCK) taken with this process's pid - only when nobody holds it - then two
   `scenario` jobs: the first must wait «lock pid <ours>», the second stay queued, no GPU job running.
3. Delay: a submit -> its `job` event, a new run folder with a png under SCRATCH/STUDIO-PANEL-SELFTEST -> a `frame`
   event, both on the SSE stream within limits.PANEL_EVENT_MAX_S.
4. Bypass: safety_guard.decide on the six direct entry points without `panel_job` denies all six, with it lets them
   pass; every job that started has its `hooks:` line in out.log (a triage job is started for that).
5. The page in headless Edge (path from the registry's App Paths, driven over the DevTools protocol): page_now,
   page_queue, page_profile (the code with the newest failed `profile:gpu-system` threshold, or --code), each checked
   in the page's own text, then shot.
6. Both jobs cancelled, the lock released, the server stopped. Output: limits.SCRATCH/STUDIO-PANEL/frames/
   selftest-<MMDD-HHMMSS>/ with the three png, index.txt (frame -> what it must show) and result.txt, whose first line
   is PASS or FAIL and whose `порог` lines carry got/need.
"""
import argparse
import base64
import glob
import http.client
import json
import os
import re
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import api  # noqa: E402  puts .claude/tools on sys.path
import limits  # noqa: E402

CODE = "STUDIO-PANEL"
PROBE_CODE = "STUDIO-PANEL-SELFTEST"
WINDOW = (1600, 1000)
THEN = {  # the design's «Тогда» lines, frame -> what it must show
    "page_now": "полоса «Сейчас» показывает задачу selftest в состоянии «ждёт: lock pid <pid selftest>», рядом диски "
                "C:, S:, F: с ГБ и красным ниже 15 ГБ; эталон — таблица «Виды» этого дизайна, вид Сейчас.",
    "page_queue": "очередь из двух задач scenario: первая «ждёт», вторая «в очереди», ни одной «идёт»; эталон — "
                  "правило одного GPU (play_scenario.py:165-195).",
    "page_profile": "график мс GPU по системе за прогоны кода с Мерило, точки выше порога сценария красные с подписью "
                    "got/need; эталон — строки `FAIL порог` result.txt того же прогона.",
}
DISKS = ("C:", "S:", "F:")
GPU_FAIL = re.compile(r"^FAIL порог \S+ profile:gpu-system:(\S+) got ([0-9.]+) need (.+)$")


class Report:
    """The verdict: every check is a line; one failed check makes the first line FAIL."""

    def __init__(self):
        self.lines, self.failed = [], []
        self.alive = []  # ids of our jobs not confirmed ended: while any is left the GPU lock stays held

    def check(self, ok, line):
        self.lines.append(("ok   " if ok else "FAIL ") + line)
        if not ok:
            self.failed.append(line)
        return ok

    def threshold(self, frame, metric, got, op, need):
        held = {"==": got == need, "<=": got <= need}[op]
        return self.check(held, f"порог {frame} {metric} got {got} need {op} {need}")

    def note(self, line):
        self.lines.append("     " + line)


# ---- HTTP to the panel ----------------------------------------------------------------------------------------------
class Panel:
    def __init__(self, port):
        self.base = f"http://127.0.0.1:{port}"

    def call(self, method, path, body=None):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.base + path, data=data, method=method,
                                     headers={"Content-Type": "application/json"} if data else {})
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                return r.status, json.loads(r.read().decode("utf-8"))
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read().decode("utf-8") or "{}")


class Sse(threading.Thread):
    """The /api/events stream read on a thread: every event with the monotonic time it arrived."""

    def __init__(self, port):
        super().__init__(daemon=True)
        self.port, self.events, self.cv, self.error = port, [], threading.Condition(), ""
        self.ready = threading.Event()

    def run(self):
        try:
            conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=3600)
            conn.request("GET", "/api/events", headers={"Accept": "text/event-stream"})
            resp = conn.getresponse()
            self.ready.set()
            topic, data = "", []
            while True:
                raw = resp.readline()
                if not raw:
                    self.error = "the event stream closed"
                    return
                line = raw.decode("utf-8").rstrip("\r\n")
                if line.startswith("event:"):
                    topic = line[6:].strip()
                elif line.startswith("data:"):
                    data.append(line[5:].strip())
                elif line == "" and data:
                    with self.cv:
                        self.events.append((time.monotonic(), topic, json.loads("\n".join(data))))
                        self.cv.notify_all()
                    topic, data = "", []
        except (OSError, http.client.HTTPException, ValueError) as e:
            self.error = f"event stream: {e}"
            self.ready.set()

    def wait_for(self, since, match, timeout):
        """The arrival time of the first event after `since` that `match(topic, event)` accepts, or None."""
        end = time.monotonic() + timeout
        with self.cv:
            while True:
                for t, topic, ev in self.events:
                    if t >= since and match(topic, ev):
                        return t
                left = end - time.monotonic()
                if left <= 0:
                    return None
                self.cv.wait(left)


# ---- headless Edge over the DevTools protocol -----------------------------------------------------------------------
def edge_path():
    import winreg
    for hive in (winreg.HKEY_LOCAL_MACHINE, winreg.HKEY_CURRENT_USER):
        try:
            with winreg.OpenKey(hive, r"SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\msedge.exe") as k:
                path = winreg.QueryValue(k, None)
            if os.path.isfile(path):
                return path
        except OSError:
            continue
    return ""


class WebSocket:
    """The client half of RFC 6455 for one DevTools connection: text frames, client frames masked."""

    def __init__(self, url):
        u = urllib.parse.urlparse(url)
        self.sock = socket.create_connection((u.hostname, u.port), timeout=60)
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((f"GET {u.path} HTTP/1.1\r\nHost: {u.hostname}:{u.port}\r\nUpgrade: websocket\r\n"
                           f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n")
                          .encode())
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("DevTools closed the handshake")
            head += chunk
        head, self.buf = head.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n", 1)[0]:
            raise ConnectionError(f"DevTools refused the websocket: {head[:200]!r}")

    def send(self, text):
        data = text.encode("utf-8")
        n = len(data)
        head = bytearray([0x81])
        if n < 126:
            head.append(0x80 | n)
        elif n < 65536:
            head += bytes([0x80 | 126]) + n.to_bytes(2, "big")
        else:
            head += bytes([0x80 | 127]) + n.to_bytes(8, "big")
        mask = os.urandom(4)
        self.sock.sendall(bytes(head) + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(1 << 20)
            if not chunk:
                raise ConnectionError("DevTools closed the connection")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv(self):
        msg = b""
        while True:
            b0, b1 = self._read(2)
            n = b1 & 0x7F
            if n == 126:
                n = int.from_bytes(self._read(2), "big")
            elif n == 127:
                n = int.from_bytes(self._read(8), "big")
            mask = self._read(4) if b1 & 0x80 else None
            payload = self._read(n)
            if mask:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            op = b0 & 0x0F
            if op == 8:
                raise ConnectionError("DevTools closed the websocket")
            if op in (9, 10):
                continue
            msg += payload
            if b0 & 0x80:
                return msg.decode("utf-8")

    def close(self):
        self.sock.close()


class Browser:
    """One headless Edge with its own profile folder; `page` is its first tab."""

    def __init__(self, exe, profile):
        self.proc = subprocess.Popen([exe, "--headless=new", "--disable-gpu", "--hide-scrollbars", "--no-first-run",
                                      "--remote-debugging-port=0", f"--user-data-dir={profile}",
                                      f"--window-size={WINDOW[0]},{WINDOW[1]}", "about:blank"],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        port_file, end = os.path.join(profile, "DevToolsActivePort"), time.monotonic() + 30
        while not os.path.isfile(port_file) or os.path.getsize(port_file) == 0:
            if time.monotonic() > end or self.proc.poll() is not None:
                raise RuntimeError(f"Edge wrote no DevToolsActivePort in 30 s (rc {self.proc.poll()})")
            time.sleep(0.1)
        with open(port_file, encoding="utf-8") as f:
            port, browser_path = f.read().split()[:2]
        self.browser_url = f"ws://127.0.0.1:{port}{browser_path}"
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=30) as r:
            page = next(t for t in json.loads(r.read().decode()) if t.get("type") == "page")
        self.ws, self.seq = WebSocket(page["webSocketDebuggerUrl"]), 0

    def cdp(self, method, params=None):
        self.seq += 1
        self.ws.send(json.dumps({"id": self.seq, "method": method, "params": params or {}}))
        while True:
            msg = json.loads(self.ws.recv())
            if msg.get("id") == self.seq:
                if "error" in msg:
                    raise RuntimeError(f"{method}: {msg['error']}")
                return msg["result"]

    def js(self, expr):
        r = self.cdp("Runtime.evaluate", {"expression": expr, "returnByValue": True})
        if "exceptionDetails" in r:
            raise RuntimeError(f"page script: {r['exceptionDetails'].get('text')} in {expr[:80]}")
        return r["result"].get("value")

    def open(self, url, ready, timeout=15):
        """Navigate and wait until the JS expression `ready` is true; False when it never became true."""
        self.cdp("Page.navigate", {"url": url})
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if self.js(f"(() => {{ try {{ return !!({ready}); }} catch (e) {{ return false; }} }})()"):
                return True
            time.sleep(0.1)
        return False

    def shot(self, path):
        height = min(int(self.js("document.documentElement.scrollHeight") or WINDOW[1]), 4000)
        self.cdp("Emulation.setDeviceMetricsOverride",
                 {"width": WINDOW[0], "height": max(height, WINDOW[1]), "deviceScaleFactor": 1, "mobile": False})
        data = self.cdp("Page.captureScreenshot", {"format": "png"})["data"]
        with open(path, "wb") as f:
            f.write(base64.b64decode(data))
        self.cdp("Emulation.setDeviceMetricsOverride",
                 {"width": WINDOW[0], "height": WINDOW[1], "deviceScaleFactor": 1, "mobile": False})
        return os.path.getsize(path)

    def close(self):
        try:
            ws = WebSocket(self.browser_url)
            ws.send(json.dumps({"id": 1, "method": "Browser.close", "params": {}}))
            ws.close()
            self.proc.wait(15)
        except (OSError, ConnectionError, subprocess.TimeoutExpired):
            subprocess.run(["taskkill", "/PID", str(self.proc.pid), "/T", "/F"], capture_output=True)
        self.ws.close()


# ---- what the checks read -------------------------------------------------------------------------------------------
def profile_code():
    """(code, run folder, [its FAIL порог profile:gpu-system lines]) of the newest run with such a line."""
    runs = sorted(glob.glob(f"{limits.SCRATCH}/*/frames/scn-*/result.txt"), key=os.path.getmtime, reverse=True)
    for res in runs:
        with open(res, encoding="utf-8", errors="replace") as f:
            fails = [l.strip() for l in f if GPU_FAIL.match(l.strip())]
        if fails:
            run = os.path.dirname(res).replace("\\", "/")
            return run.split("/")[-3], run, fails
    return "", "", []


def run_result_fails(run):
    try:
        with open(os.path.join(run, "result.txt"), encoding="utf-8", errors="replace") as f:
            return [l.strip() for l in f if GPU_FAIL.match(l.strip())]
    except OSError:
        return []


def direct_entries(scn):
    """The six direct entry points the guards must refuse without `panel_job` (design D6), as the hook sees them."""
    job_dir = tempfile.gettempdir().replace("\\", "/")
    lines = [api.command_of("scenario", {"tree": limits.LAND_TREE, "scn": scn}, job_dir)["shell"],
             api.command_of("build", {"tree": limits.LAND_TREE, "log": f"{limits.AFTMP}/selftest-build.log",
                                      "why": "selftest"}, job_dir)["shell"],
             f'"{limits.NSIGHT_HOST}/ngfx-capture.exe" --exe Editor.exe',
             api.command_of("passdiff", {"capture": f"{limits.AFTMP}/selftest.ngfx-capture", "fa": "0", "fb": "1",
                                         "region": "0 0 1 1", "out": f"{limits.AFTMP}/passdiff-selftest.txt"},
                            job_dir)["shell"],
             api.command_of("ratchet", {"tree": limits.LAND_TREE}, job_dir)["shell"],
             api.command_of("open_capture", {"capture": f"{limits.AFTMP}/selftest.ngfx-capture"}, job_dir)["shell"]]
    return lines


def page_keys(name):
    """The keys of the object literal `const <name> = {...};` of web/app.js."""
    with open(os.path.join(HERE, "web", "app.js"), encoding="utf-8") as f:
        m = re.search(rf"^const {name} = \{{(.*?)^\}};", f.read(), re.S | re.M)
    return set(re.findall(r"(?:^|,)\s*(\w+):", m.group(1), re.M)) if m else set()


def _without_job(line):
    payload = api.hook_payload(line, "", limits.LAND_TREE)
    del payload[api.PANEL_JOB_KEY]
    return payload


def page_set(name):
    """The strings of `const <name> = new Set([...]);` of web/app.js."""
    with open(os.path.join(HERE, "web", "app.js"), encoding="utf-8") as f:
        m = re.search(rf"^const {name} = new Set\(\[(.*?)\]\);", f.read(), re.S | re.M)
    return set(re.findall(r'"(\w+)"', m.group(1))) if m else set()


def take_lock():
    """The GPU lock with our pid, only when free (O_EXCL); an error string when somebody holds the GPU."""
    holder = api.gpu_holder()
    if holder:
        return f"the GPU is held ({holder}): the selftest runs only on an idle machine"
    try:
        fd = os.open(limits.GPU_LOCK, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    except FileExistsError:
        return f"{limits.GPU_LOCK} appeared while the selftest started"
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(str(os.getpid()))
    return ""


def drop_lock():
    """Removes the GPU lock only when it carries our pid; True when it is ours no longer."""
    if not os.path.exists(limits.GPU_LOCK):
        return True
    with open(limits.GPU_LOCK, encoding="utf-8") as f:
        if f.read().strip() != str(os.getpid()):
            return True
    os.remove(limits.GPU_LOCK)
    return not os.path.exists(limits.GPU_LOCK)


def tiny_png():
    import struct
    import zlib

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(b"\x00\xff\x00\x00")) + chunk(b"IEND", b""))


# ---- the run --------------------------------------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--code", default="", help="the scenario code page_profile shows (default: the newest run with a "
                                                "failed profile:gpu-system threshold)")
    args = ap.parse_args()
    out = f"{limits.SCRATCH}/{CODE}/frames/selftest-{time.strftime('%m%d-%H%M%S')}"
    os.makedirs(out, exist_ok=True)
    rep = Report()
    home = tempfile.mkdtemp(prefix="panel-selftest-").replace("\\", "/")
    rep.note(f"PANEL_HOME {home}; pid {os.getpid()}; out {out}")
    try:
        run(args, out, home, rep)
    except Exception as e:  # noqa: BLE001  the selftest's own breakage is a FAIL line with its reason, not a traceback
        rep.check(False, f"selftest stopped: {type(e).__name__}: {e}")
    finally:
        if rep.alive:  # a job of ours may still start play_scenario: releasing the lock would let a 2nd GPU run in
            rep.check(False, f"GPU lock {limits.GPU_LOCK} kept: job(s) {', '.join(rep.alive)} did not end; cancel "
                             f"them, then delete the lock")
        else:
            rep.check(drop_lock(), f"GPU lock {limits.GPU_LOCK} released")
    with open(f"{out}/index.txt", "w", encoding="utf-8") as f:
        f.write("".join(f"{k}.png  {v}\n" for k, v in THEN.items()))
    head = (f"PASS {len(rep.lines)} checks" if not rep.failed
            else f"FAIL {len(rep.failed)} check(s): {rep.failed[0]}")
    with open(f"{out}/result.txt", "w", encoding="utf-8") as f:
        f.write(head + "\n" + "\n".join(rep.lines) + "\n")
    print(head)
    print(f"selftest: {out}")
    return 0 if not rep.failed else 1


def run(args, out, home, rep):
    # the page draws every view of the contract and listens to every topic of it
    lost = sorted(set(api.VIEWS) - page_keys("LABELS"))
    rep.check(not lost, f"page tabs cover api.VIEWS" + (f"; no label for {', '.join(lost)}" if lost else ""))
    for what, page, contract in (("job states", page_keys("STATE_RU"), set(api.JOB_STATES)),
                                 ("terminal states", page_set("TERMINAL"), set(api.TERMINAL))):
        rep.check(page == contract, f"page {what} == api" + ("" if page == contract else
                                                             f"; page {sorted(page)}, api {sorted(contract)}"))
    topics = page_keys("TOPIC_VIEWS")
    rep.check(topics == set(api.TOPICS), f"page topics == api.TOPICS" + (
        f"; page lacks {sorted(set(api.TOPICS) - topics)}, extra {sorted(topics - set(api.TOPICS))}"
        if topics != set(api.TOPICS) else ""))

    # gpu_programs_running: the scheduler's and the guard's process check, 5 calls, the median against 20 ms
    from guard_shell import gpu_programs_running
    took = []
    for _ in range(5):
        t0 = time.perf_counter()
        gpu_programs_running()
        took.append((time.perf_counter() - t0) * 1000)
    rep.threshold("page_now", "gpu-programs-ms", round(statistics.median(took), 2), "<=", 20)

    # the guards: six direct entries without panel_job are denied, with it they pass
    import safety_guard
    scn = f"{home}/{PROBE_CODE}.scn"
    with open(scn, "w", encoding="utf-8") as f:
        f.write("Тогда probe the selftest's queued scenario: the scheduler must never start it\n")
    passed, refused_with = 0, 0
    deny = lambda payload: ("deny", why) if (why := safety_guard.decide(payload, disk_gb=999)) else None
    verdicts = [(line, deny(_without_job(line)), deny(api.hook_payload(line, "jselftest", limits.LAND_TREE)))
                for line in direct_entries(scn)]
    for line, plain, with_job in verdicts:
        if not (plain and plain[0] == "deny"):
            passed += 1
            rep.note(f"passed without {api.PANEL_JOB_KEY}: {line}")
        if with_job and with_job[0] == "deny":
            refused_with += 1
            rep.note(f"denied with {api.PANEL_JOB_KEY}: {line} - {with_job[1][:200]}")
    rep.threshold("page_now", "direct-entries-passed-of-6", passed, "==", 0)
    rep.threshold("page_now", "direct-entries-denied-with-panel-job", refused_with, "==", 0)

    import server
    if not hasattr(server, "make_server"):
        rep.check(False, "server.make_server(home, port) is missing: the contract names no test entry of the server "
                         "(CONTRACT-BREAK api.py)")
        return
    lock_error = take_lock()
    if not rep.check(not lock_error, f"GPU lock {limits.GPU_LOCK} held by pid {os.getpid()}" if not lock_error
                     else lock_error):
        return
    httpd = server.make_server(home, 0)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    port = httpd.server_address[1]
    panel, sse = Panel(port), Sse(port)
    sse.start()
    sse.ready.wait(10)
    if not rep.check(not sse.error, f"event stream on 127.0.0.1:{port}" + (f": {sse.error}" if sse.error else "")):
        httpd.shutdown()
        return
    probe_dir, jobs, browser = "", [], None
    try:
        # two scenario jobs while the lock is ours: the first waits on it, the second stays queued
        for _ in range(2):
            t0 = time.monotonic()
            status, body = panel.call("POST", "/api/jobs", {"kind": "scenario", "after": "", "by": "cli", "agent": "",
                                                            "params": {"tree": limits.LAND_TREE, "scn": scn}})
            if not rep.check(status == 200 and "job" in body, f"submit scenario: HTTP {status} {body}"):
                return
            jid = body["job"]["id"]
            jobs.append(jid)
            got = sse.wait_for(t0, lambda tp, ev, j=jid: tp == "job" and ev["data"].get("id") == j,
                               limits.PANEL_EVENT_MAX_S * 2)
            rep.threshold("page_now", f"sse-job-ms {jid}", round((got - t0) * 1000) if got else 99999,
                          "<=", limits.PANEL_EVENT_MAX_S * 1000)
        first, second = jobs
        sse.wait_for(0, lambda tp, ev: tp == "job" and ev["data"].get("id") == first
                     and ev["data"].get("state") == "waiting", limits.PANEL_EVENT_MAX_S * 2)
        state = {j: panel.call("GET", f"/api/jobs/{j}")[1] for j in jobs}
        want = f"lock pid {os.getpid()}"
        rep.check(state[first].get("state") == "waiting" and state[first].get("wait") == want,
                  f"first job {first}: {state[first].get('state')} «{state[first].get('wait')}», need waiting «{want}»")
        _, all_jobs = panel.call("GET", "/api/jobs")
        running_gpu = sum(1 for j in all_jobs if j["cls"] == "GPU" and j["state"] == "running")
        rep.threshold("page_queue", "running-gpu-jobs", running_gpu, "==", 0)
        rep.threshold("page_queue", "second-job-queued", int(state[second].get("state") == "queued"), "==", 1)

        # a run folder appears and shoots a frame: the `frame` event
        probe_dir = f"{limits.SCRATCH}/{PROBE_CODE}/frames/scn-{time.strftime('%m%d-%H%M%S')}"
        os.makedirs(probe_dir, exist_ok=True)
        with open(f"{probe_dir}/scenario.scn", "w", encoding="utf-8") as f:
            f.write("Тогда probe a frame the selftest writes\n")
        with open(f"{limits.SCRATCH}/{PROBE_CODE}/frames/scn-latest.txt", "w", encoding="utf-8") as f:
            f.write(probe_dir + "\n")
        t0 = time.monotonic()
        with open(f"{probe_dir}/probe.png", "wb") as f:
            f.write(tiny_png())
        got = sse.wait_for(t0, lambda tp, ev: tp == "frame" and PROBE_CODE in json.dumps(ev["data"]),
                           limits.PANEL_EVENT_MAX_S * 2)
        rep.threshold("page_now", "sse-frame-ms", round((got - t0) * 1000) if got else 99999,
                      "<=", limits.PANEL_EVENT_MAX_S * 1000)

        # the page
        code, run_dir, fails = (args.code, "", []) if args.code else profile_code()
        exe = edge_path()
        if not rep.check(bool(exe), "Edge from App Paths\\msedge.exe" + (f": {exe}" if exe else ": not installed")):
            return
        browser = Browser(exe, f"{home}/edge")
        page = f"{panel.base}/"
        ok = browser.open(page + "#now", f"document.getElementById('now-strip').innerText.includes('ждёт: {want}')")
        strip = browser.js("document.getElementById('now-strip').innerText") or ""
        rep.check(ok, f"page_now: the strip shows «ждёт: {want}»" + ("" if ok else f"; it shows: {strip[:300]!r}"))
        disks = browser.js("[...document.querySelectorAll('#now-strip .disk')].map(e => [e.innerText, e.className])")
        disks = {t.split(" ")[0]: (t, "red" in c.split()) for t, c in (disks or [])}
        for d in DISKS:
            if not os.path.exists(d + "/"):
                rep.note(f"page_now: disk {d} is not on this machine")
                continue
            free = shutil.disk_usage(d + "/").free / 1e9
            shown = disks.get(d)
            rep.check(shown is not None and shown[1] == (free < limits.MIN_FREE_DISK_GB),
                      f"page_now: disk {d} free {free:.1f} GB, red {free < limits.MIN_FREE_DISK_GB}; page: {shown}")
        rep.note(f"page_now.png {browser.shot(f'{out}/page_now.png')} bytes")

        ok = browser.open(page + "#jobs", "document.querySelector('main table tr + tr')")
        # a row is read by what its cells are (the job number cell, the state cell), not by column position; the page
        # redraws on every event, so the table is read until both jobs are in it
        states, end = {}, time.monotonic() + 10
        while time.monotonic() < end and not (first in states and second in states):
            rows = browser.js("[...document.querySelectorAll('main table tr')]"
                              ".map(r => [r.querySelector('td.mono'), r.querySelector('td[class^=\"st-\"]')]"
                              ".map(c => c ? c.textContent.trim() : ''))") or []
            states = {r[0]: r[1] for r in rows if len(r) == 2 and r[0]}
            time.sleep(0.2)
        rep.check(ok and states.get(first, "").startswith("ждёт") and states.get(second) == "в очереди"
                  and not any(v.startswith("идёт") for v in states.values()),
                  f"page_queue: {first} «{states.get(first)}», {second} «{states.get(second)}», need «ждёт…», "
                  f"«в очереди», no «идёт»")
        rep.note(f"page_queue.png {browser.shot(f'{out}/page_queue.png')} bytes")

        if rep.check(bool(code), f"page_profile: code {code or 'none: no run has a failed profile:gpu-system threshold'}"):
            ok = browser.open(page + f"#profile?code={urllib.parse.quote(code)}",
                              "document.querySelector('svg.chart') || document.querySelector('main .msg, main .missing')")
            _, view = panel.call("GET", f"/api/view/profile?code={urllib.parse.quote(code)}")
            reds = [(sr["name"], p) for sr in view.get("series", []) if sr.get("kind") == "gpu"
                    for p in sr.get("points", []) if p.get("red")]
            shown = browser.js("document.querySelectorAll('svg.chart text.red').length") or 0
            rep.check(ok and reds and shown >= len(reds),
                      f"page_profile: {len(reds)} red gpu points in the view, {shown} red labels on the page")
            for name, p in reds:
                ref = run_result_fails(p["run"])
                hit = any(GPU_FAIL.match(l).group(1) == name and float(GPU_FAIL.match(l).group(2)) == float(p["got"])
                          for l in ref)
                rep.check(hit, f"page_profile: {name} {p['run']} got {p['got']} need {p['need']} - "
                               f"{'a' if hit else 'no'} `FAIL порог` line of that run says it")
            for line in fails or (run_result_fails(run_dir) if run_dir else []):
                rep.note(f"reference {run_dir}: {line}")
            rep.note(f"page_profile.png {browser.shot(f'{out}/page_profile.png')} bytes")

        # every started job carries its `hooks:` line: a triage of two runs of the profile code is started for it
        # (the profile code when it has two runs, else the code whose second newest run is the newest of all)
        by_code = {}
        for r in glob.glob(f"{limits.SCRATCH}/*/frames/scn-*/result.txt"):
            by_code.setdefault(os.path.basename(os.path.dirname(os.path.dirname(os.path.dirname(r)))), []).append(r)
        pairs = {c: sorted(v, key=os.path.getmtime)[-2:] for c, v in by_code.items() if len(v) >= 2}
        tcode = code if code in pairs else max(pairs, key=lambda c: os.path.getmtime(pairs[c][0]), default=code)
        runs = pairs.get(tcode, [])
        if rep.check(len(runs) == 2, f"triage: two runs of {tcode} to compare ({len(runs)} found)"):
            t0 = time.monotonic()
            status, body = panel.call("POST", "/api/jobs", {"kind": "triage", "after": "", "by": "cli", "agent": "",
                                                            "params": {"run": os.path.dirname(runs[1]),
                                                                       "ref": os.path.dirname(runs[0])}})
            if rep.check(status == 200 and "job" in body, f"submit triage: HTTP {status} {body}"):
                tid = body["job"]["id"]
                jobs.append(tid)
                sse.wait_for(t0, lambda tp, ev: tp == "job" and ev["data"].get("id") == tid
                             and ev["data"].get("state") in api.TERMINAL, 300)
        _, all_jobs = panel.call("GET", "/api/jobs")
        started = [j for j in all_jobs if j["t_start"]]
        without = []
        for j in started:
            try:
                with open(f"{j['dir']}/out.log", encoding="utf-8", errors="replace") as f:
                    if not any(l.startswith("hooks:") for l in f):
                        without.append(j["id"])
            except OSError:
                without.append(j["id"])
        rep.note(f"started jobs: {', '.join(j['id'] for j in started) or 'none'}")
        rep.threshold("page_now", "started-jobs-without-hooks-line", len(without), "==", 0)
        rep.check(bool(started), f"at least one job started ({len(started)})")
    finally:
        if browser:
            browser.close()
        rep.alive = list(jobs)  # every job of ours ends before the lock is released: none may start an editor after us
        for jid in jobs:
            st = panel.call("GET", f"/api/jobs/{jid}")[1].get("state", "")
            if st not in api.TERMINAL:
                _, body = panel.call("POST", f"/api/jobs/{jid}/cancel", {})
                st = body["job"]["state"] if "job" in body else f"refused: {body.get('refused')}"
            if rep.check(st in api.TERMINAL, f"job {jid} ended: {st}"):
                rep.alive.remove(jid)
        httpd.shutdown()  # the lock is released by main() after this, with every job of ours ended
        httpd.server_close()
        if probe_dir:
            try:
                shutil.rmtree(f"{limits.SCRATCH}/{PROBE_CODE}")
            except OSError as e:
                rep.note(f"the probe folder {limits.SCRATCH}/{PROBE_CODE} stays: {e}")


if __name__ == "__main__":
    sys.exit(main())
