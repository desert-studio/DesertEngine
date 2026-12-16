#!/usr/bin/env python3
"""selftest - the acceptance of the studio panel (STUDIO-PANEL and STUDIO-PANEL-UX, designs «## Приёмка»): a wrapper
feature has no editor scenario, this script is its scenario. It runs on the built batch:

  python scripts/Dev/studio_panel/selftest.py [--code CODE]

0. Everything the panel reads of the studio lives in a temporary STAGE set before the first import: STUDIO_HOME
   (pipeline, guard log, ratchet rows, PANEL_HOME with its power.jsonl), DESERT_PROGRESS_DIR and the build ledger.
   The dumps folder (limits.MINIDUMP_DIR, no environment key) is pointed at the stage in-process with one dump of
   6 h ago. Only the GPU lock, the disks and the windows are the machine's own.
1. A panel server on that PANEL_HOME and port 0, in this process (server.make_server).
2. The machine's GPU lock (limits.GPU_LOCK) taken with this process's pid - only when nobody holds it - then two
   `scenario` jobs: the first must wait «lock pid <ours>», the second stay queued, no GPU job running.
3. Delay: a submit -> its `job` event, a new run folder with a png under SCRATCH/STUDIO-PANEL-SELFTEST -> a `frame`
   event, both on the SSE stream within limits.PANEL_EVENT_MAX_S.
4. Bypass: agent_guard.decide on the six direct entry points without `panel_job` denies all six, with it lets them
   pass; every job that started has its `hooks:` line in out.log (a triage job is started for that).
5. The page in headless Edge (path from the registry's App Paths, driven over the DevTools protocol): page_now,
   page_queue, page_profile (the code with the newest failed `profile:gpu-system` threshold, or --code), each checked
   in the page's own text, then shot.
6. Both scenario jobs cancelled, then fake progress records (STUDIO-PANEL-UX), written as progress.py writes them:
   page_land - a landing (merge, build, built done; ratchet running) with its build, a ratchet 4 of 8 with one red and
   a scenario at step 7 of 31 with 3 of 5 frames; ratchet rows for its ETA; a live agent whose last call is a command.
   The delay from os.replace of a record to the `progress` event in the browser; build_gate.py run as the hook on
   `BUILD_WHY="x (y)" bash <LAND>/.claude/tools/build_land.sh ...` must answer (no bypass) and write one ledger row.
   page_stall - a ratchet that ran across a 23:53-08:08 sleep (power.jsonl): its slept scenario and a scenario with no
   sign of life for 20 minutes. page_history - every chain ended, a build root ended before the jobs: «Недавно» mixes
   them with the jobs by time, «Требует внимания» holds no old BSOD.
7. The jobs ended, the lock released, the server stopped. Output: limits.SCRATCH/STUDIO-PANEL/frames/
   selftest-<MMDD-HHMMSS>/ with the six png, index.txt (frame -> what it must show) and result.txt, whose first line
   is PASS or FAIL and whose `порог` lines carry got/need.
"""
import argparse
import base64
import datetime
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
# limits reads these at import: the machine's studio state, progress records, sleeps and build ledger stay untouched,
# and the fake chains below are the only ones the page sees
STAGE = tempfile.mkdtemp(prefix="panel-selftest-").replace("\\", "/")
os.environ["DESERT_STUDIO_HOME"] = f"{STAGE}/studio"
os.environ["DESERT_PROGRESS_DIR"] = f"{STAGE}/progress"
os.environ["BUILD_GATE_LEDGER"] = f"{STAGE}/build_ledger.jsonl"
import api  # noqa: E402  puts .claude/tools on sys.path
import limits  # noqa: E402
import progress  # noqa: E402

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
    "page_land": "наверху одна строка «Посадка … · Ратчет K из N · осталось ≈ … (до ЧЧ:ММ) · красных R»; ниже карточка "
                 "цепочки со степпером Слияние → Сборка → Отметка сборки → Ратчет → Приёмка → Посадка, у пройденных "
                 "шагов — длительность. Видны полоса K/N, текущий сценарий с идущим временем, строка «шаг k из n: …» "
                 "и полоса кадров, чипы красных. Видеокарта: «занята: Ратчет … › Прогон …». Ни одного «pid » и ни "
                 "одной команды агента.",
    "page_stall": "над карточкой жёлтая плашка «ПК спал 23:53–08:08» у прогона, который шёл поперёк сна, и красная "
                  "плашка «нет хода N мин (последний признак жизни ЧЧ:ММ, …)» у прогона без признаков жизни дольше "
                  "limits.STALL_MINUTES. Прогон, прерванный сном, не красный.",
    "page_history": "«Требует внимания» пуст при старых BSOD; под статусом «Недавно» — посадка, сборка и прогоны "
                    "ратчета вперемешку с Oasis-задачами по времени.",
}
DISKS = ("C:", "S:", "F:")
NIGHT_S = 8 * 3600 + 15 * 60  # the sleep of the design's measurement (12-16): 23:53 -> 08:08
SECRET_CMD = "git push origin task/selftest-secret-push"  # the fake agent's last call: never on «Сейчас»
RATCHET_ITEMS = [f"Scenarios/Selftest/SELFTEST-{i}.scn" for i in range(1, 9)]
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


def page_pairs(name):
    """The (key, "string") pairs of `const <name> = {...};` of web/app.js, in their order."""
    with open(os.path.join(HERE, "web", "app.js"), encoding="utf-8") as f:
        m = re.search(rf"^const {name} = \{{(.*?)^\}};", f.read(), re.S | re.M)
    return re.findall(r'(\w+):\s*"([^"]*)"', m.group(1)) if m else []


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


# ---- fake chains (STUDIO-PANEL-UX): progress records as progress.Record writes them ----------------------------------
def night_of(now):
    """(t_sleep, t_wake) of a 23:53 -> 08:08 sleep that ended at least an hour before `now`."""
    d = datetime.datetime.fromtimestamp(now - 3600)
    wake = d.replace(hour=8, minute=8, second=0, microsecond=0)
    if wake > d:
        wake -= datetime.timedelta(days=1)
    return wake.timestamp() - NIGHT_S, wake.timestamp()


class Chains:
    """The fake records of one selftest: every progress.FIELDS key, this process's pid and boot (so they are live while
    not ended), the awake clock of each moment with the night's sleep taken out, published with os.replace."""

    def __init__(self, night):
        self.now, self.awake_now, self.night = time.time(), progress.awake_s(), night

    def awake(self, t):
        s, w = self.night
        return self.awake_now - (self.now - t) + (max(0.0, w - max(t, s)) if t < w else 0.0)

    def make(self, rid, kind, title, t_start, **fields):
        r = {"id": rid, "v": progress.V, "kind": kind, "title": title, "pid": os.getpid(),
             "boot": progress.boot_epoch(), "parent": "", "job": "", "tree": f"{STAGE}/land", "log": "", "run_dir": "",
             "state": "running", "wait": "", "rc": None, "reason": "", "t_start": t_start, "t_end": 0.0,
             "t_beat": t_start, "awake_start": 0.0, "awake_beat": 0.0, "steps": [], "items": [], "k": 0, "n": 0,
             "item": "", "t_item": 0.0, "awake_item": 0.0, "done": [], "line": "", "line_k": 0, "line_n": 0}
        r.update(fields)
        return r

    def publish(self, r):
        """Writes the record; the wall time just before its os.replace (the reader can see it from then on)."""
        r["awake_start"], r["awake_beat"] = self.awake(r["t_start"]), self.awake(r["t_beat"])
        r["awake_item"] = self.awake(r["t_item"]) if r["item"] else 0.0
        os.makedirs(limits.PROGRESS_DIR, exist_ok=True)
        path = f"{limits.PROGRESS_DIR}/{r['id']}.json"
        with open(path + ".tmp", "w", encoding="utf-8") as f:
            json.dump(r, f, ensure_ascii=False)
        t = time.time()
        os.replace(path + ".tmp", path)
        return t

    def end(self, r, t_end, state="done"):
        for st in r["steps"]:
            if st["state"] == "running":
                st.update(state=state, t_end=t_end)
        r.update(state=state, rc=0 if state == "done" else 1, t_end=t_end, t_beat=t_end, item="", wait="")
        return self.publish(r)


def steps_of(*spans):
    """progress.Record.step entries: (name, state, t_start, t_end)."""
    return [{"name": n, "label": progress.STEP_LABELS[n], "state": st, "t_start": a, "t_end": b} for n, st, a, b in spans]


def run_folder(path, frames, shot, when):
    """A play_scenario run folder: scenario.scn with one `Тогда` per frame, the first `shot` frames as png, every
    file and the folder dated `when` (the readers take the newest file as a sign of life)."""
    os.makedirs(path, exist_ok=True)
    with open(f"{path}/scenario.scn", "w", encoding="utf-8") as f:
        f.write("".join(f"Тогда {n} the selftest's frame {n}\n" for n in frames))
    for n in frames[:shot]:
        with open(f"{path}/{n}.png", "wb") as f:
            f.write(tiny_png())
    for name in os.listdir(path):
        os.utime(f"{path}/{name}", (when, when))
    os.utime(path, (when, when))
    return path


def page_state(browser):
    """What the «Сейчас» page shows, read in one call."""
    return browser.js("""(() => {
      const txt = e => e ? e.innerText : "";
      const land = document.querySelector("section.card.chain[data-kind=land]");
      const rb = document.querySelector("section.card.chain .blk[data-kind=ratchet]");
      const sb = document.querySelector("section.card.chain .blk[data-kind=scenario]");
      return {
        status: txt(document.getElementById("status")), gpu: txt(document.getElementById("gpu")),
        text: document.body.innerText,
        steps: land ? [...land.querySelectorAll("li.step")].map(li => [li.dataset.step, txt(li.querySelector(".name")),
          li.className, txt(li.querySelector(".dur"))]) : [],
        kn: txt(rb && rb.querySelector(".kn")), kbar: !!(rb && rb.querySelector(".bar > i")),
        item: txt(rb && rb.querySelector(".item")), itemTick: !!(rb && rb.querySelector(".item .tick")),
        line: txt(sb && sb.querySelector(".line")), framesN: txt(sb && sb.querySelector(".frames-n")),
        framesBar: !!(sb && sb.querySelector(".bar > i")),
        reds: [...document.querySelectorAll(".chip.red")].map(a => [a.innerText, a.getAttribute("href") || ""]),
        banners: [...document.querySelectorAll(".banner")].map(b => [b.dataset.kind, b.className, b.innerText]),
        agents: txt(document.getElementById("agents")),
        alerts: [...document.querySelectorAll("#alerts li")].map(li => li.innerText),
        recent: [...document.querySelectorAll("#recent tr[data-kind]")].map(r => [r.dataset.kind, r.innerText]),
      };
    })()""") or {}


def build_gate_answer(log):
    """build_gate.py run as Claude Code runs the hook, on the forced-build form with a parenthesis in BUILD_WHY (D4):
    (its stdout - empty is the bypass: Claude Code then runs the command unasked -, its stderr, the ledger rows naming
    `log`)."""
    land = limits.LAND_TREE
    cmd = f'BUILD_WHY="selftest (a forced rerun)" bash {land}/.claude/tools/build_land.sh {land} {log}'
    gate = os.path.join(os.path.dirname(os.path.abspath(limits.__file__)), "build_gate.py")
    payload = {"hook_event_name": "PreToolUse", "tool_name": "Bash", "tool_input": {"command": cmd}, "cwd": land}
    p = subprocess.run([sys.executable, gate], input=json.dumps(payload), capture_output=True, text=True,
                       encoding="utf-8", timeout=60)
    rows = 0
    try:
        with open(limits.BUILD_LEDGER, encoding="utf-8") as f:
            rows = sum(1 for l in f if l.strip() and json.loads(l).get("log", "").replace("\\", "/") == log)
    except FileNotFoundError:
        rows = 0  # the gate wrote no ledger at all
    return p.stdout.strip(), p.stderr.strip()[:300], rows


# ---- the run --------------------------------------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--code", default="", help="the scenario code page_profile shows (default: the newest run with a "
                                                "failed profile:gpu-system threshold)")
    args = ap.parse_args()
    out = f"{limits.SCRATCH}/{CODE}/frames/selftest-{time.strftime('%m%d-%H%M%S')}"
    os.makedirs(out, exist_ok=True)
    rep = Report()
    home = limits.PANEL_HOME
    os.makedirs(home, exist_ok=True)  # under STUDIO_HOME: the stage's pipeline, guard log and ratchet rows go beside it
    rep.note(f"STAGE {STAGE}; PANEL_HOME {home}; pid {os.getpid()}; out {out}")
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
                                 ("terminal states", page_set("TERMINAL"), set(api.TERMINAL)),
                                 ("activity states", page_keys("ACT_RU"), set(progress.STATES) | {"lost"}),
                                 ("stall banners", page_keys("BANNER"), set(api.STALL_KINDS))):
        rep.check(page == contract, f"page {what} == api" + ("" if page == contract else
                                                             f"; page {sorted(page)}, api {sorted(contract)}"))
    steps = page_pairs("LAND_STEPS")
    rep.check(steps == list(progress.STEP_LABELS.items()), f"page LAND_STEPS == progress.STEP_LABELS, in order" + (
        "" if steps == list(progress.STEP_LABELS.items()) else f"; page {steps}"))
    probe = Chains((0.0, 0.0)).make("probe", "scenario", "", 0.0)
    if not rep.check(set(probe) == set(progress.FIELDS), "the fake records carry exactly progress.FIELDS" + (
            "" if set(probe) == set(progress.FIELDS) else f"; extra {sorted(set(probe) - set(progress.FIELDS))}, "
                                                          f"missing {sorted(set(progress.FIELDS) - set(probe))}")):
        return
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
    import agent_guard
    scn = f"{home}/{PROBE_CODE}.scn"
    with open(scn, "w", encoding="utf-8") as f:
        f.write("Тогда probe the selftest's queued scenario: the scheduler must never start it\n")
    passed, refused_with = 0, 0
    dry, agent_guard.DRY = agent_guard.DRY, True  # judged, not logged: no made-up denies in the guard's real log
    try:
        verdicts = [(line, agent_guard.decide(_without_job(line)),
                     agent_guard.decide(api.hook_payload(line, "jselftest", limits.LAND_TREE)))
                    for line in direct_entries(scn)]
    finally:
        agent_guard.DRY = dry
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
    # the night's sleep and the ratchet history the readers find when they start (STUDIO-PANEL-UX fixtures)
    t_run = time.time()
    night = night_of(t_run)
    os.makedirs(f"{home}/cache", exist_ok=True)
    with open(f"{home}/cache/power.jsonl", "w", encoding="utf-8") as f:
        f.write(json.dumps({"t_sleep": night[0], "t_wake": night[1], "reason": "Application API",
                            "wake_source": "Power Button", "caller": "", "during": ["selftest-night", "selftest-slept"]},
                           ensure_ascii=False) + "\n")
    with open(f"{limits.STUDIO_HOME}/ratchet-selftest0.txt", "w", encoding="utf-8") as f:
        f.write("ratchet selftest0 (the selftest's history rows for the ETA)\n"
                + "".join(f"{item}\t5.0 мин\tPASS\n" for item in RATCHET_ITEMS))
    # a BSOD of this morning in the stage's dumps folder: the readers look limits.MINIDUMP_DIR up on every check (it has
    # no environment key), so the «old BSOD» of page_history exists on a machine that has none
    limits.MINIDUMP_DIR = f"{STAGE}/minidump"
    os.makedirs(limits.MINIDUMP_DIR, exist_ok=True)
    dump = f"{limits.MINIDUMP_DIR}/121626-selftest-01.dmp"
    with open(dump, "wb") as f:
        f.write(b"PAGEDU64")
    os.utime(dump, (t_run - 6 * 3600, t_run - 6 * 3600))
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
        rows = browser.js("[...document.querySelectorAll('main table')[0].querySelectorAll('tr')].slice(1)"
                          ".map(r => [...r.children].map(c => c.innerText))") or []
        states = {r[1]: r[4] for r in rows if len(r) > 4}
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
        runs = sorted(glob.glob(f"{limits.SCRATCH}/{code}/frames/scn-*/result.txt"), key=os.path.getmtime)[-2:]
        if rep.check(len(runs) == 2, f"triage: two runs of {code} to compare ({len(runs)} found)"):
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

        # the scenario jobs end (the lock stays ours: no real GPU run may start under the fake chains)
        for jid in (first, second):
            _, body = panel.call("POST", f"/api/jobs/{jid}/cancel", {})
            rep.note(f"job {jid} cancelled: {body.get('job', {}).get('state') or body.get('refused')}")
        chains = Chains(night)
        page_land(rep, out, browser, page, chains)
        page_stall(rep, out, browser, page, chains)
        page_history(rep, out, browser, page, panel, chains, t_run)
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


def page_land(rep, out, browser, page, chains):
    """A landing in its ratchet: the status line, the stepper, K of N, the ETA, the step line, the GPU named by the
    chain, no pid and no agent command; then the progress event delay and the build gate on a forced build."""
    now = time.time()
    aid = "selftest-agent"
    with open(limits.PIPELINE, "w", encoding="utf-8") as f:
        json.dump({"v": 1, "features": {}, "runs": {aid: {"code": "SELFTEST-AGENT", "type": "engineer",
                                                           "t0": now - 600}}}, f)
    with open(limits.GUARD_LOG, "w", encoding="utf-8") as f:
        for call in ({"t": now - 900, "agent": "", "type": "", "tool": "Read", "decision": "allow", "note": "",
                      "cmd": ""},
                     {"t": now - 120, "agent": aid, "type": "engineer", "tool": "Read", "decision": "allow",
                      "note": "", "cmd": ""},
                     {"t": now - 60, "agent": aid, "type": "engineer", "tool": "Bash", "decision": "allow",
                      "note": "", "cmd": SECRET_CMD}):
            f.write(json.dumps(call, ensure_ascii=False) + "\n")
    log = f"{STAGE}/build_selftest.log"
    with open(log, "w", encoding="utf-8") as f:
        f.write("[1/1630] Building CXX object Common.cpp.obj\n[1630/1630] Linking CXX executable Editor.exe\n"
                "build rc=0 errors=0\n")
    c = chains
    land = c.make("selftest-land", "land", "посадка SELFTEST+2", now - 3000, t_beat=now - 5,
                  steps=steps_of(("merge", "done", now - 3000, now - 2880), ("build", "done", now - 2880, now - 1800),
                                 ("built", "done", now - 1800, now - 1740), ("ratchet", "running", now - 1740, 0.0)))
    build = c.make("selftest-build", "build", "сборка SELFTEST+2", now - 2880, parent=land["id"], log=log)
    ratchet = c.make("selftest-ratchet", "ratchet", "ratchet SELFTEST+2", now - 1740, parent=land["id"],
                     items=RATCHET_ITEMS, n=len(RATCHET_ITEMS), k=4, item=RATCHET_ITEMS[3], t_item=now - 120,
                     t_beat=now - 5,
                     done=[{"item": RATCHET_ITEMS[0], "verdict": "PASS", "s": 300.0, "slept_s": 0.0, "t": now - 1440},
                           {"item": RATCHET_ITEMS[1], "verdict": "FAIL порог selftest got 2 need <= 1", "s": 280.0,
                            "slept_s": 0.0, "t": now - 1160},
                           {"item": RATCHET_ITEMS[2], "verdict": "PASS", "s": 320.0, "slept_s": 0.0, "t": now - 840}])
    red_run = run_folder(f"{STAGE}/runs/scn-red", ["f1", "f2"], 2, now - 1160)
    red = c.make("selftest-red", "scenario", RATCHET_ITEMS[1], now - 1440, parent=ratchet["id"], run_dir=red_run)
    run4 = run_folder(f"{STAGE}/runs/scn-4", ["f1", "f2", "f3", "f4", "f5"], 3, now - 3)
    scn = c.make("selftest-scn4", "scenario", RATCHET_ITEMS[3], now - 120, parent=ratchet["id"], run_dir=run4,
                 line="frames 16 --series q100 --warmup 30", line_k=7, line_n=31, t_beat=now - 3)
    for r in (land, build, ratchet, red, scn):
        c.publish(r)
    c.end(build, now - 1800)
    c.end(red, now - 1160, "failed")

    ok = browser.open(page + "#now", "document.getElementById('status').innerText.includes('Ратчет 4 из 8') && "
                                     "document.querySelector('section.card.chain .blk[data-kind=scenario] .line') && "
                                     "document.getElementById('agents')", 20)
    v = page_state(browser)
    rep.check(ok, "page_land: the chain is on the page" + ("" if ok else f"; status {v.get('status', '')[:300]!r}"))
    want = [[n, label] for n, label in progress.STEP_LABELS.items()]
    shown = [s[:2] for s in v.get("steps", [])]
    states = [s[2].split()[-1] for s in v.get("steps", [])]
    durs = [s[3] for s in v.get("steps", [])]
    stepper = (shown == want and states == ["st-done"] * 3 + ["st-running"] + ["st-pending"] * 2
               and all(durs[:4]) and not any(durs[4:]))
    rep.note(f"page_land stepper: {v.get('steps')}")
    rep.threshold("page_land", "landing-step-shown", int(stepper), "==", 1)
    status = v.get("status", "")
    rep.note(f"page_land status: {status}")
    rep.threshold("page_land", "ratchet-k-of-n-shown",
                  int("Ратчет 4 из 8" in status and v.get("kn") == "4 из 8" and v.get("kbar", False)), "==", 1)
    rep.threshold("page_land", "eta-shown", int(bool(re.search(r"осталось ≈ \S.* \(до \d\d:\d\d\)", status))),
                  "==", 1)
    rep.check(status.startswith("Посадка SELFTEST+2") and "красных 1" in status,
              "page_land: the status line names the landing and «красных 1»")
    rep.check(v.get("itemTick", False) and "SELFTEST-4" in v.get("item", ""),
              f"page_land: the current scenario with its running time: {v.get('item')!r}")
    rep.check(v.get("line", "").startswith("шаг 7 из 31: frames 16 --series q100"),
              f"page_land: the step line: {v.get('line')!r}")
    rep.check(v.get("framesN", "").startswith("кадры 3 из 5") and v.get("framesBar", False),
              f"page_land: the frames bar: {v.get('framesN')!r}")
    reds = v.get("reds", [])
    link = f"#run?dir={urllib.parse.quote(red_run, safe='')}"  # the page's encodeURIComponent of a plain path
    rep.check(len(reds) == 1 and "SELFTEST-2" in reds[0][0] and reds[0][1] == link,
              f"page_land: one red chip linking its run: {reds}")
    rep.check("занята: Ратчет SELFTEST+2 › Прогон SELFTEST-4" in v.get("gpu", ""),
              f"page_land: the GPU named by its chain: {v.get('gpu')!r}")
    text = v.get("text", "")
    rep.check("SELFTEST-AGENT" in v.get("agents", ""), f"page_land: the live agent as a chip: {v.get('agents')!r}")
    rep.check("pid " not in text, "page_land: no «pid » on the page" + (
        "" if "pid " not in text else f": …{text[max(0, text.find('pid ') - 80):text.find('pid ') + 40]!r}…"))
    rep.check(SECRET_CMD not in text and "selftest-secret-push" not in text,
              "page_land: no agent command on the page")
    rep.note(f"page_land.png {browser.shot(f'{out}/page_land.png')} bytes")

    # a record replaced on disk -> the `progress` event in the browser
    browser.js("window.__prog = []; window.__es = new EventSource('/api/events');"
               "window.__es.addEventListener('progress', e => window.__prog.push([Date.now(), e.data])); true")
    end = time.monotonic() + 10
    while time.monotonic() < end and browser.js("window.__es.readyState") != 1:
        time.sleep(0.05)
    scn.update(line="frames 16 --series q101 --warmup 30", line_k=8, t_beat=time.time())
    t0 = c.publish(scn) * 1000
    got, end = 0, time.monotonic() + limits.PANEL_EVENT_MAX_S * 2
    while not got and time.monotonic() < end:
        got = browser.js("(window.__prog.find(p => p[1].includes('q101')) || [0])[0]") or 0
        time.sleep(0.02)
    browser.js("window.__es.close(); true")
    rep.threshold("page_land", "progress-event-ms", round(got - t0) if got else 99999,
                  "<=", limits.PANEL_EVENT_MAX_S * 1000)

    # the forced-build form with a parenthesis: the gate answers and writes its one ledger row
    gate_log = f"{limits.AFTMP}/land-selftest-{time.strftime('%m%d-%H%M%S')}.log"
    answer, err, rows = build_gate_answer(gate_log)
    rep.note(f"build_gate: {answer[:300] or 'empty answer'}" + (f"; stderr {err}" if err else ""))
    rep.threshold("page_land", "guard-bypass", int(not answer), "==", 0)
    rep.threshold("page_land", "land-build-ledger-rows", rows, "==", 1)
    land["steps"][-1].update(state="done", t_end=time.time())
    land["steps"] += steps_of(("accept", "done", time.time(), time.time()), ("land", "running", time.time(), 0.0))
    ratchet["done"] += [{"item": i, "verdict": "PASS", "s": 300.0, "slept_s": 0.0, "t": time.time()}
                        for i in RATCHET_ITEMS[3:]]
    ratchet.update(k=len(RATCHET_ITEMS))
    c.end(scn, time.time())
    c.end(ratchet, time.time())
    c.end(land, time.time())


def page_stall(rep, out, browser, page, chains):
    """A night ratchet: its first scenario slept 23:53-08:08 (a yellow banner, no red), its current one silent 20 min."""
    c, now = chains, time.time()
    s, w = c.night
    items = ["Scenarios/Selftest/SELFTEST-SLEPT.scn", "Scenarios/Selftest/SELFTEST-SILENT.scn",
             "Scenarios/Selftest/SELFTEST-LAST.scn"]
    night = c.make("selftest-night", "ratchet", "ratchet LAND-NIGHT", s - 1800, items=items, n=3, k=2, item=items[1],
                   t_item=now - 1200, t_beat=now - 1200,
                   done=[{"item": items[0], "verdict": f"СОН проспано {NIGHT_S - 199} с", "s": 600.0,
                          "slept_s": float(NIGHT_S), "t": w + 120},
                         {"item": items[0], "verdict": "PASS", "s": 290.0, "slept_s": 0.0, "t": w + 410}])
    slept = c.make("selftest-slept", "scenario", items[0], s - 600, parent=night["id"],
                   run_dir=run_folder(f"{STAGE}/runs/scn-slept", ["f1", "f2"], 2, w + 120))
    silent = c.make("selftest-silent", "scenario", items[1], now - 1200, parent=night["id"], t_beat=now - 1200,
                    run_dir=run_folder(f"{STAGE}/runs/scn-silent", ["f1", "f2", "f3"], 1, now - 1200),
                    line="Ждать 600", line_k=3, line_n=12)
    for r in (night, slept, silent):
        c.publish(r)
    c.end(slept, w + 120)

    ok = browser.open(page + "#now", "document.querySelector('.banner.yellow[data-kind=sleep]') && "
                                     "document.querySelector('.banner.red[data-kind=silent]')", 20)
    v = page_state(browser)
    banners = v.get("banners", [])
    for kind, cls, text in banners:
        rep.note(f"page_stall banner {kind} ({cls}): {text}")
    rep.check(ok, "page_stall: the banners are on the page")
    rep.threshold("page_stall", "sleep-23:53-flagged", int(any(
        k == "sleep" and "yellow" in cls.split() and "SELFTEST-SLEPT" in t and "23:53" in t and "08:08" in t
        for k, cls, t in banners)), "==", 1)
    rep.threshold("page_stall", "stall-flag-shown", int(any(
        k == "silent" and "red" in cls.split() and "SELFTEST-SILENT" in t and "нет хода" in t
        and re.search(r"последний признак жизни \d\d:\d\d", t) for k, cls, t in banners)), "==", 1)
    red_slept = [t for k, cls, t in banners if "red" in cls.split() and "SELFTEST-SLEPT" in t]
    red_slept += [t for t, _ in v.get("reds", []) if "SELFTEST-SLEPT" in t]
    rep.check(not red_slept and "красных 0" in v.get("status", ""),
              f"page_stall: the run the sleep cut is not red ({red_slept}; status {v.get('status', '')!r})")
    rep.note(f"page_stall.png {browser.shot(f'{out}/page_stall.png')} bytes")
    night["done"].append({"item": items[1], "verdict": "PASS", "s": 310.0, "slept_s": 0.0, "t": time.time()})
    night["done"].append({"item": items[2], "verdict": "PASS", "s": 300.0, "slept_s": 0.0, "t": time.time()})
    night.update(k=3)
    c.end(silent, time.time())
    c.end(night, time.time())


def page_history(rep, out, browser, page, panel, chains, t_run):
    """Everything ended: «Недавно» mixes the chains with the Oasis jobs by time; old BSODs raise no alert."""
    c = chains
    log = f"{STAGE}/build_nightly.log"
    with open(log, "w", encoding="utf-8") as f:
        f.write("[812/812] Linking CXX executable Runtime.exe\nbuild rc=0 errors=0\n")
    early = c.make("selftest-nightly", "build", "сборка SELFTEST-NIGHTLY", t_run - 1800, log=log)
    c.publish(early)
    c.end(early, t_run - 600)  # before the selftest's jobs: they fall between it and the landing

    ok = browser.open(page + "#now", "document.querySelector('#recent tr[data-kind=build]') && "
                                     "document.getElementById('status').innerText.includes('Машина свободна')", 20)
    v = page_state(browser)
    rep.check(ok, f"page_history: every chain ended, the build root in «Недавно»; status {v.get('status', '')!r}")
    alerts = v.get("alerts", [])
    for a in alerts:
        rep.note(f"page_history alert: {a}")
    bsod = panel.call("GET", "/api/state")[1].get("bsod") or {}
    if rep.check(bsod.get("file", "").startswith(limits.MINIDUMP_DIR),
                 f"page_history: the readers see the stage's BSOD of 6 h ago ({bsod or 'bsod null'})"):
        rep.threshold("page_history", "stale-bsod-in-alerts",
                      sum(1 for a in alerts if re.search(r"BSOD|синий экран|bugcheck", a, re.I)), "==", 0)
    else:
        rep.note("порог page_history stale-bsod-in-alerts не измерен: на стадии нет старого BSOD")
    kinds = [k for k, _ in v.get("recent", [])]
    rep.note(f"page_history «Недавно»: {kinds}")
    jobs_at = [i for i, k in enumerate(kinds) if k == "job"]
    at = {k: kinds.index(k) for k in ("ratchet", "land", "build") if k in kinds}
    rep.check(len(at) == 3 and len(jobs_at) == 3 and at["ratchet"] < at["land"] < jobs_at[0]
              and jobs_at[-1] < at["build"],
              "page_history: «Недавно» by time - the night ratchet, the landing, the three jobs, the early build")
    rep.note(f"page_history.png {browser.shot(f'{out}/page_history.png')} bytes")


if __name__ == "__main__":
    sys.exit(main())
