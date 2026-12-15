#!/usr/bin/env python3
"""studio_panel.server - the panel's one server on the machine (design STUDIO-PANEL, D1).

http.server.ThreadingHTTPServer on 127.0.0.1 only, the routes of api.py, Server-Sent Events on /api/events (a `job`
event on every job change, the readers' events every limits.PANEL_POLL_S, `: keepalive` every KEEPALIVE_S). One
watcher thread (Observer): readers.poll(), then the queue's scheduling pass. One server per machine: the pid file
limits.PANEL_HOME/server.pid {"pid", "port", "boot"} plus /api/ping - a second `serve` refuses while the first answers.
Started by scripts/Dev/oasis.py (`serve`, or detached when a client finds no server).
"""
import json
import mimetypes
import os
import queue
import socket
import sys
import threading
import time
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, unquote, urlsplit

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)  # the panel's modules import each other flat (`import api`), as readers.py and selftest.py do
import api  # noqa: E402
import jobs  # noqa: E402
import readers  # noqa: E402
import limits  # noqa: E402  (api.py put .claude/tools on sys.path)

KEEPALIVE_S = 15       # api.py: `: keepalive` every 15 s on /api/events
SUBSCRIBER_MAX = 1000  # events a client may fall behind before its stream is closed (EventSource reconnects)
WEB = os.path.join(HERE, "web").replace("\\", "/")
PID_FILE = limits.PANEL_HOME + "/server.pid"  # the machine's server only (serve); a make_server for a test writes none
_TYPES = {".html": "text/html; charset=utf-8", ".js": "text/javascript; charset=utf-8",
          ".css": "text/css; charset=utf-8", ".json": "application/json", ".txt": "text/plain; charset=utf-8",
          ".log": "text/plain; charset=utf-8", ".scn": "text/plain; charset=utf-8", ".md": "text/plain; charset=utf-8",
          ".csv": "text/plain; charset=utf-8", ".png": "image/png", ".svg": "image/svg+xml"}


def content_type(path):
    ext = os.path.splitext(path)[1].lower()
    return _TYPES.get(ext) or mimetypes.guess_type(path)[0] or "application/octet-stream"


def write_json_atomic(path, obj):
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(obj, f, ensure_ascii=False)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


class Hub:
    """Observer: every subscriber (an open /api/events) has its own queue; publish puts an Event in each."""

    def __init__(self):
        self._subs = []
        self._lock = threading.Lock()

    def subscribe(self):
        q = queue.Queue(maxsize=SUBSCRIBER_MAX)
        with self._lock:
            self._subs.append(q)
        return q

    def unsubscribe(self, q):
        with self._lock:
            if q in self._subs:
                self._subs.remove(q)

    def publish(self, topic, data, t=None):
        event = {"topic": topic, "t": t or time.time(), "data": data}
        with self._lock:
            for q in list(self._subs):
                try:
                    q.put_nowait(event)
                except queue.Full:  # a client that stopped reading: its stream ends, its EventSource reconnects
                    self._subs.remove(q)
                    while not q.empty():
                        q.get_nowait()
                    q.put_nowait(None)


class ExclusiveServer(ThreadingHTTPServer):
    """The port is the one-server-per-machine lock: no address reuse, and on Windows SO_EXCLUSIVEADDRUSE (there
    SO_REUSEADDR, ThreadingHTTPServer's default, lets a second server bind the same port and run a second queue)."""
    allow_reuse_address = False
    daemon_threads = True

    def server_bind(self):
        if os.name == "nt":
            self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        super().server_bind()

    def shutdown(self):
        """Stops the watcher, the open event streams and serve_forever (called from another thread than it)."""
        self.panel.stop.set()
        super().shutdown()


class Panel:
    """The server's state on one home: its queue (home/jobs.jsonl, home/jobs/), seen.json, the event hub."""

    def __init__(self, home, port):
        self.home = home
        self.seen_path = f"{home}/seen.json"
        self.stop = threading.Event()
        self._errors = set()
        self.hub = Hub()
        self.seen_lock = threading.Lock()
        # bound first: a second server fails here, before its Queue folds and rewrites the live server's journal
        self.httpd = ExclusiveServer(("127.0.0.1", port), Handler)
        self.httpd.panel = self
        self.port = self.httpd.server_address[1]
        try:
            self.queue = jobs.Queue(self._job_changed, home)
        except OSError:
            self.httpd.server_close()
            raise
        for job in self.queue.listing():  # the journal's jobs before this start: a bugcheck binds to the job it killed
            readers.note_job(job)
        self.watcher = threading.Thread(target=self.watch, name="panel-watcher", daemon=True)

    def _job_changed(self, job):
        readers.note_job(job)
        self.hub.publish("job", job)

    def _report(self, where):
        """A watcher step raised: the traceback goes to the server log once per distinct error, the watcher goes on
        (the queue keeps scheduling while a reader is broken)."""
        text = traceback.format_exc()
        if text not in self._errors:
            self._errors.add(text)
            print(f"[panel] {time.strftime('%H:%M:%S')} {where} failed:\n{text}", file=sys.stderr, flush=True)

    def watch(self):
        while not self.stop.is_set():
            t0 = time.time()
            try:
                for event in readers.poll():
                    self.hub.publish(event["topic"], event["data"], event.get("t"))
                    if event["topic"] == "window" and event["data"].get("dialog"):
                        self.queue.note_dialog(event["data"])
            except Exception:  # noqa: BLE001 - reported to the server log by _report
                self._report("readers.poll")
            try:
                self.queue.tick()
            except Exception:  # noqa: BLE001
                self._report("the scheduling pass")
            self.stop.wait(max(0.0, limits.PANEL_POLL_S - (time.time() - t0)))

    def seen(self, kind, key):
        with self.seen_lock:
            try:
                with open(self.seen_path, encoding="utf-8") as f:
                    seen = json.load(f)
            except FileNotFoundError:
                seen = {"report": [], "feed": 0.0}
            if kind == "report":
                if key not in seen["report"]:
                    seen["report"].append(key)
            else:
                seen["feed"] = float(key)
            write_json_atomic(self.seen_path, seen)


class Handler(BaseHTTPRequestHandler):
    server_version = "DesertStudioPanel/1"

    def log_message(self, fmt, *args):  # the access log of a one-user localhost server is noise
        pass

    @property
    def panel(self):
        return self.server.panel

    # -- answers
    def _send(self, code, body, ctype):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _json(self, code, obj):
        self._send(code, json.dumps(obj, ensure_ascii=False).encode("utf-8"), "application/json; charset=utf-8")

    def _refuse(self, reason, code=409):
        self._json(code, {"refused": reason})

    def _file(self, path):
        try:
            with open(path, "rb") as f:
                body = f.read()
        except OSError as e:
            return self._refuse(f"cannot read {path}: {e.strerror}", 404)
        self._send(200, body, content_type(path))

    def _foreign(self):
        """A request another site's page made (CSRF) or a name rebound to this address: refused."""
        host = (self.headers.get("Host") or "").split(":")[0]
        if host not in ("127.0.0.1", "localhost"):
            return f"host {host!r} is not this machine's panel"
        origin = self.headers.get("Origin")
        if origin and urlsplit(origin).hostname not in ("127.0.0.1", "localhost"):
            return f"origin {origin} may not drive the panel"
        return None

    def _body(self):
        try:
            n = int(self.headers.get("Content-Length") or 0)
            data = json.loads(self.rfile.read(n).decode("utf-8")) if n else {}
        except (ValueError, UnicodeDecodeError) as e:
            return None, f"the body is not JSON: {e}"
        return (data, None) if isinstance(data, dict) else (None, "the body is not a JSON object")

    # -- GET
    def do_GET(self):
        why = self._foreign()
        if why:
            return self._refuse(why, 403)
        url = urlsplit(self.path)
        path, query = unquote(url.path), {k: v[0] for k, v in parse_qs(url.query).items()}
        parts = [p for p in path.split("/") if p]
        q = self.panel.queue
        if path == "/":
            return self._file(f"{WEB}/index.html")
        if parts[:1] == ["web"] and len(parts) == 2:
            target = os.path.normpath(os.path.join(WEB, parts[1]))
            if os.path.dirname(target) != os.path.normpath(WEB):
                return self._refuse(f"{parts[1]} is not a page file")
            return self._file(target)
        if path == "/api/ping":
            return self._json(200, {"ok": True, "pid": os.getpid(), "boot": q.boot})
        if path == "/api/state":
            state = readers.snapshot()
            state.update({"jobs": q.listing(), "queue": q.order()})
            return self._json(200, state)
        if path == "/api/events":
            return self._events()
        if parts[:2] == ["api", "view"] and len(parts) == 3:
            out = readers.view(parts[2], query)
            return self._json(409 if "refused" in out else 200, out)
        if path == "/api/file":
            target = query.get("path", "")
            if not readers.file_allowed(target):
                return self._refuse(f"{target} is outside the folders the panel shows")
            return self._file(target)
        if path == "/api/jobs":
            return self._json(200, q.listing())
        if parts[:2] == ["api", "jobs"] and len(parts) in (3, 4):
            job = q.get(parts[2])
            if not job:
                return self._refuse(f"no job {parts[2]}", 404)
            if len(parts) == 3:
                return self._json(200, job)
            if parts[3] == "log":
                return self._log(job, query.get("from", "0"))
        return self._refuse(f"no route {path}", 404)

    def _log(self, job, start):
        if not start.isdigit():
            return self._refuse(f"from is a byte offset, got {start!r}")
        start, log = int(start), f"{job['dir']}/out.log"
        try:
            with open(log, "rb") as f:
                f.seek(start)
                data = f.read()
        except FileNotFoundError:
            data = b""  # the hook chain has not answered yet: nothing written
        except OSError as e:
            return self._refuse(f"cannot read {log}: {e.strerror}")
        self._json(200, {"from": start, "to": start + len(data), "text": data.decode("utf-8", "replace"),
                         "done": job["state"] in api.TERMINAL})

    def _events(self):
        sub = self.panel.hub.subscribe()
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            self.wfile.write(b": connected\n\n")
            self.wfile.flush()
            while not self.panel.stop.is_set():
                try:
                    event = sub.get(timeout=KEEPALIVE_S)
                except queue.Empty:
                    self.wfile.write(b": keepalive\n\n")
                    self.wfile.flush()
                    continue
                if event is None:
                    return
                data = json.dumps(event, ensure_ascii=False)
                self.wfile.write(f"event: {event['topic']}\ndata: {data}\n\n".encode("utf-8"))
                self.wfile.flush()
        except OSError:  # the client closed the stream
            pass
        finally:
            self.panel.hub.unsubscribe(sub)

    # -- POST
    def do_POST(self):
        why = self._foreign()
        if why:
            return self._refuse(why, 403)
        path = urlsplit(self.path).path
        parts = [p for p in path.split("/") if p]
        body, why = self._body()
        if why:
            return self._refuse(why)
        q = self.panel.queue
        if path == "/api/jobs":
            job, why = q.submit(str(body.get("kind", "")), body.get("params") or {}, str(body.get("after") or ""),
                                str(body.get("by") or "cli"), str(body.get("agent") or ""))
            return self._refuse(why) if why else self._json(200, {"job": job})
        if path == "/api/jobs/resume":
            return self._json(200, {"resumed": q.resume()})
        if parts[:2] == ["api", "jobs"] and len(parts) == 4 and parts[3] == "cancel":
            job, why = q.cancel(parts[2])
            return self._refuse(why) if why else self._json(200, {"job": job})
        if path == "/api/seen":
            kind, key = body.get("kind"), str(body.get("key", ""))
            if kind not in ("report", "feed") or not key:
                return self._refuse("seen: kind is report or feed, key is not empty")
            if kind == "feed":
                try:
                    float(key)
                except ValueError:
                    return self._refuse(f"seen: a feed key is the time seen, got {key!r}")
            self.panel.seen(kind, key)
            return self._json(200, {"ok": True})
        return self._refuse(f"no route {path}", 404)


def running_server():
    """{"pid", "port", "boot"} of the server that answers on its pid file's port, else None."""
    try:
        with open(PID_FILE, encoding="utf-8") as f:
            info = json.load(f)
        import urllib.request
        with urllib.request.urlopen(f"http://127.0.0.1:{info['port']}/api/ping", timeout=2) as r:
            ping = json.load(r)
    except (OSError, ValueError, KeyError):
        return None
    return info if ping.get("pid") == info.get("pid") else None


def make_server(home, port):
    """A server on `home` (its PANEL_HOME) and 127.0.0.1:`port` (0 = a free one, read server_address[1]) with its
    watcher and scheduler running; the caller runs serve_forever() and stops it with shutdown(), then server_close().
    OSError when the port is taken or the home is not writable. serve() is this on limits.PANEL_HOME plus the pid file;
    selftest.py uses it on a temporary home."""
    os.makedirs(home, exist_ok=True)
    panel = Panel(home.replace("\\", "/"), port)
    panel.watcher.start()
    return panel.httpd


def serve(port=limits.PANEL_PORT):
    """Runs the server until interrupted. Returns the exit code; a refusal prints its reason."""
    os.makedirs(limits.PANEL_HOME, exist_ok=True)
    other = running_server()
    if other:
        print(f"[panel] refused: a panel server already runs (pid {other['pid']}, port {other['port']})",
              file=sys.stderr, flush=True)
        return 2
    try:
        httpd = make_server(limits.PANEL_HOME, port)
    except OSError as e:
        # the bind (another server holds the port) or the journal under limits.PANEL_HOME: the error names which
        print(f"[panel] refused: cannot start on 127.0.0.1:{port}: {e}", file=sys.stderr, flush=True)
        return 2
    panel = httpd.panel
    write_json_atomic(PID_FILE, {"pid": os.getpid(), "port": panel.port, "boot": panel.queue.boot})
    print(f"[panel] serving http://127.0.0.1:{panel.port}/ pid {os.getpid()} home {limits.PANEL_HOME}", flush=True)
    try:
        httpd.serve_forever(poll_interval=limits.PANEL_POLL_S)
    except KeyboardInterrupt:
        pass
    finally:
        panel.stop.set()
        httpd.server_close()
        try:
            with open(PID_FILE, encoding="utf-8") as f:
                mine = json.load(f).get("pid") == os.getpid()
            if mine:
                os.remove(PID_FILE)
        except (OSError, ValueError):
            pass
    return 0
