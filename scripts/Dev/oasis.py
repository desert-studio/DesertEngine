#!/usr/bin/env python3
"""panel - the one client of the studio panel for the lead and the agents (design STUDIO-PANEL, D7).

Every GPU run, capture, passdiff, build and ratchet goes through the panel's queue: one GPU program on the machine,
the job survives a fall in the journal, the hook chain judges it as if typed. When no server answers, this client
starts one detached and waits limits.PANEL_START_S for it.

  python scripts/Dev/oasis.py run TREE SCN [--view MODE] [--after ID]      a scenario (MODE: a viewport view mode,
                                                                           e.g. "TSR Probe")
  python scripts/Dev/oasis.py capture TREE SCN FRAMES SCENE X0 Y0 X1 Y1    a Nsight capture after the scenario
  python scripts/Dev/oasis.py passdiff CAPTURE FA FB X0 Y0 X1 Y1 --out FILE [--grep TEXT]
  python scripts/Dev/oasis.py burst TREE OUT MODES [--route FILE]          the tree's Runtime along a saved camera
                                                                           route, OUT/<MODE>/view_<n>.png (route_burst.py)
  python scripts/Dev/oasis.py triage RUN REF                              frames_triage of two runs
  python scripts/Dev/oasis.py build TREE LOG --why WHY                     the lead's
  python scripts/Dev/oasis.py ratchet TREE                                 the lead's
  python scripts/Dev/oasis.py open CAPTURE                                 the lead's: Nsight Graphics on a capture
  python scripts/Dev/oasis.py jobs | log ID | wait ID | cancel ID | resume
  python scripts/Dev/oasis.py serve [--port N]                             the server itself (foreground)

`--agent ID` (default: the environment's CLAUDE_AGENT_ID) names the agent that asks. `wait` follows the job's events
on /api/events - no polling - and prints its end, its run folder and its log; exit 0 only when it ended `done`.
A refusal prints its reason and exits 2.
"""
import argparse
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "studio_panel"))  # the panel's modules import each other flat (`import api`)
import api  # noqa: E402
import server  # noqa: E402
import limits  # noqa: E402  (api.py put .claude/tools on sys.path)

SERVER_LOG = limits.PANEL_HOME + "/server.log"
STEP_S = 0.2  # how often a server this client started is asked whether it answers, within limits.PANEL_START_S

for _stream in (sys.stdout, sys.stderr):
    _stream.reconfigure(encoding="utf-8", errors="replace")


class Refused(Exception):
    pass


def norm(path):
    return os.path.abspath(path).replace("\\", "/")


# ---- the server -----------------------------------------------------------------------------------------------------
def server_port():
    try:
        with open(server.PID_FILE, encoding="utf-8") as f:
            return int(json.load(f)["port"])
    except (OSError, ValueError, KeyError):
        return limits.PANEL_PORT


def call(method, path, body=None, port=None, timeout=30):
    """(HTTP code, JSON) of one request; OSError when nobody answers."""
    data = json.dumps(body, ensure_ascii=False).encode("utf-8") if body is not None else None
    req = urllib.request.Request(f"http://127.0.0.1:{port or server_port()}{path}", data=data, method=method,
                                 headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.load(r)
    except urllib.error.HTTPError as e:
        return e.code, json.load(e)


def ping():
    try:
        code, out = call("GET", "/api/ping", timeout=2)
    except (OSError, ValueError):
        return False
    return code == 200 and out.get("ok") is True


def ensure_server():
    """The server answers, or this client starts it detached and waits limits.PANEL_START_S; else Refused."""
    if ping():
        return
    os.makedirs(limits.PANEL_HOME, exist_ok=True)
    argv = [sys.executable, "-u", os.path.abspath(__file__), "serve"]
    log = open(SERVER_LOG, "a", encoding="utf-8")
    log.write(f"--- {time.strftime('%Y-%m-%d %H:%M:%S')} started by scripts/Dev/oasis.py pid {os.getpid()}\n")
    log.flush()
    io = {"stdin": subprocess.DEVNULL, "stdout": log, "stderr": subprocess.STDOUT, "close_fds": True, "cwd": HERE}
    if os.name == "nt":
        flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
        try:  # out of the calling shell's job object: the server outlives the Bash call that started it
            subprocess.Popen(argv, creationflags=flags | subprocess.CREATE_BREAKAWAY_FROM_JOB, **io)
        except OSError as e:
            print(f"[panel] the server cannot leave this shell's job object ({e}): it stops when this shell's job "
                  "closes", file=sys.stderr)
            subprocess.Popen(argv, creationflags=flags, **io)
    else:
        subprocess.Popen(argv, start_new_session=True, **io)
    log.close()
    deadline = time.time() + limits.PANEL_START_S
    while time.time() < deadline:
        if ping():
            return
        time.sleep(STEP_S)
    tail = ""
    try:
        with open(SERVER_LOG, encoding="utf-8", errors="replace") as f:
            tail = "".join(f.readlines()[-8:])
    except OSError:
        pass
    raise Refused(f"the panel server did not answer within {limits.PANEL_START_S} s; {SERVER_LOG}:\n{tail}")


def request(method, path, body=None):
    ensure_server()
    code, out = call(method, path, body)
    if code != 200:
        raise Refused(out.get("refused") or f"HTTP {code}")
    return out


# ---- printing -------------------------------------------------------------------------------------------------------
def job_line(job):
    extra = job["wait"] if job["state"] == "waiting" else job["reason"]
    what = " ".join(f"{k}={v}" for k, v in job["params"].items())
    return f"{job['id']} {job['state']:<9} {job['kind']:<12} {what}" + (f"  - {extra}" if extra else "")


def end_text(job):
    lines = [f"job {job['id']} {job['state']} rc {job['rc']}" + (f": {job['reason']}" if job["reason"] else "")]
    if job["run_dir"]:
        lines.append(f"run {job['run_dir']}")
        result = os.path.join(job["run_dir"], "result.txt")
        if os.path.isfile(result):
            with open(result, encoding="utf-8", errors="replace") as f:
                lines.append(f"result {f.readline().strip()}")
    if job["dialog"]:
        lines.append(f"dialog seen: {job['dialog']}")
    lines.append(f"log {job['dir']}/out.log")
    return "\n".join(lines)


# ---- commands -------------------------------------------------------------------------------------------------------
def submit(args, kind, params):
    out = request("POST", "/api/jobs", {"kind": kind, "params": params, "after": getattr(args, "after", "") or "",
                                        "by": "cli", "agent": args.agent})
    job = out["job"]
    print(job_line(job))
    print(f"follow: python scripts/Dev/oasis.py wait {job['id']}")
    return 0


def open_events(port):
    """/api/events opened: when this returns, the server has subscribed this client (it subscribes before answering).
    A read raises OSError when the stream stays silent past two keepalives."""
    return urllib.request.urlopen(f"http://127.0.0.1:{port}/api/events", timeout=2 * server.KEEPALIVE_S)


def events(stream):
    """Yields the Events of an open /api/events stream."""
    data = []
    for raw in stream:
        line = raw.decode("utf-8", "replace").rstrip("\r\n")
        if line.startswith("data:"):
            data.append(line[5:].strip())
        elif not line and data:
            yield json.loads("\n".join(data))
            data = []


def wait(args):
    last = ""
    while True:
        ensure_server()
        try:
            with open_events(server_port()) as stream:
                code, job = call("GET", f"/api/jobs/{args.id}")  # after subscribing: no end slips between the two
                if code != 200:
                    raise Refused(job.get("refused") or f"HTTP {code}")
                if job["state"] not in api.TERMINAL:
                    for event in events(stream):
                        if event["topic"] != "job" or event["data"]["id"] != args.id:
                            continue
                        job = event["data"]
                        if job["state"] in api.TERMINAL:
                            break
                        line = job_line(job)
                        if line != last:
                            print(line, flush=True)
                            last = line
                    else:
                        raise OSError("the event stream ended")
            print(end_text(job))
            return 0 if job["state"] == "done" else 1
        except OSError as e:
            print(f"[panel] lost the server ({e}); reconnecting", file=sys.stderr, flush=True)
            time.sleep(STEP_S)  # a server that keeps dropping the stream is not hammered


def main():
    ap = argparse.ArgumentParser(prog="scripts/Dev/oasis.py", description=__doc__.split("\n\n")[0])
    ap.add_argument("--agent", default=os.environ.get("CLAUDE_AGENT_ID", ""), help="the agent id that asks")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("run")
    p.add_argument("tree")
    p.add_argument("scn")
    p.add_argument("--view", default="")
    p.add_argument("--after", default="")
    p = sub.add_parser("capture")
    p.add_argument("tree")
    p.add_argument("scn")
    p.add_argument("frames")
    p.add_argument("scene")
    p.add_argument("region", nargs=4)
    p.add_argument("--after", default="")
    p = sub.add_parser("passdiff")
    p.add_argument("capture")
    p.add_argument("fa")
    p.add_argument("fb")
    p.add_argument("region", nargs=4)
    p.add_argument("--out", required=True)
    p.add_argument("--grep", default="")
    p.add_argument("--after", default="")
    p = sub.add_parser("triage")
    p.add_argument("run")
    p.add_argument("ref")
    p = sub.add_parser("build")
    p.add_argument("tree")
    p.add_argument("log")
    p.add_argument("--why", required=True)
    p.add_argument("--after", default="")
    p = sub.add_parser("burst")
    p.add_argument("tree")
    p.add_argument("out")
    p.add_argument("modes")
    p.add_argument("--route", default="")
    p.add_argument("--scene", default="")
    p.add_argument("--count", default="")
    p.add_argument("--after", default="")
    p = sub.add_parser("ratchet")
    p.add_argument("tree")
    p = sub.add_parser("open")
    p.add_argument("capture")
    sub.add_parser("jobs")
    for name in ("log", "wait", "cancel"):
        sub.add_parser(name).add_argument("id")
    sub.add_parser("resume")
    p = sub.add_parser("serve")
    p.add_argument("--port", type=int, default=limits.PANEL_PORT)
    args = ap.parse_args()

    if args.cmd == "serve":
        return server.serve(args.port)
    try:
        if args.cmd == "run":
            params = {"tree": norm(args.tree), "scn": norm(args.scn)}
            if args.view:
                params["view"] = args.view
            return submit(args, "scenario", params)
        if args.cmd == "capture":
            return submit(args, "capture", {"tree": norm(args.tree), "scn": norm(args.scn), "frames": args.frames,
                                            "scene": args.scene, "region": " ".join(args.region)})
        if args.cmd == "passdiff":
            params = {"capture": norm(args.capture), "fa": args.fa, "fb": args.fb, "region": " ".join(args.region),
                      "out": norm(args.out)}
            if args.grep:
                params["grep"] = args.grep
            return submit(args, "passdiff", params)
        if args.cmd == "triage":
            return submit(args, "triage", {"run": norm(args.run), "ref": norm(args.ref)})
        if args.cmd == "build":
            return submit(args, "build", {"tree": norm(args.tree), "log": norm(args.log), "why": args.why})
        if args.cmd == "burst":
            params = {"tree": norm(args.tree), "out": norm(args.out), "modes": args.modes}
            for key in ("route", "scene", "count"):
                if getattr(args, key):
                    params[key] = norm(args.route) if key == "route" else getattr(args, key)
            return submit(args, "burst", params)
        if args.cmd == "ratchet":
            return submit(args, "ratchet", {"tree": norm(args.tree)})
        if args.cmd == "open":
            return submit(args, "open_capture", {"capture": norm(args.capture)})
        if args.cmd == "jobs":
            for job in request("GET", "/api/jobs"):
                print(job_line(job))
            return 0
        if args.cmd == "log":
            out = request("GET", f"/api/jobs/{args.id}/log?from=0")
            sys.stdout.write(out["text"])
            return 0
        if args.cmd == "cancel":
            print(job_line(request("POST", f"/api/jobs/{args.id}/cancel", {})["job"]))
            return 0
        if args.cmd == "resume":
            ids = request("POST", "/api/jobs/resume", {})["resumed"]
            print(f"resumed {len(ids)}: {' '.join(ids)}" if ids else "nothing held")
            return 0
        if args.cmd == "wait":
            return wait(args)
    except Refused as e:
        print(f"refused: {e}", file=sys.stderr)
        return 2
    return 2


if __name__ == "__main__":
    sys.exit(main())
