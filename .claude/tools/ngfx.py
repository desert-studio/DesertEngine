"""Nsight Graphics capture from a script: a JSON-RPC client over ngfx-mcp (native profile, stdio).

  python .claude/tools/ngfx.py call TOOL '{json args}' [--out FILE]
      One Graphics Debugger tool call; prints a short digest (or the JSON into FILE).
  python .claude/tools/ngfx.py passes CAPTURE [--depth N] [--grep TEXT]
      The render graph's pass labels per captured frame: frame, depth, first..last event, name. Caches the event
      tree beside the capture (CAPTURE.events.json).
  python .claude/tools/ngfx.py passdiff CAPTURE FA FB --region X0 Y0 X1 Y1 [--grep TEXT] [--out FILE] [--dump DIR]
      Live replay: every output image of every top-level pass (draw attachments, compute storage images) read at the
      pass's end in frames FA and FB, and their difference in a region given as fractions of the image (required). Per output: mean |A-B| / mean |A| and the share of pixels whose change is above 25 % of
      their value. The first pass where the change jumps is where a frame-to-frame flicker is born.

The server keeps one capture session per process, so multi-step work (open, go online, read images) runs
inside one invocation of a subcommand of this file.
"""
import json
import os
import subprocess
import sys
import threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import limits  # noqa: E402

NG = limits.NSIGHT_HOST
MCP = os.path.join(NG, "ngfx-mcp.exe")


class Client:
    def __init__(self):
        self.p = subprocess.Popen([MCP, "--profile", "native", "--transport", "stdio", "--log-level", "warning"],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.next_id = 0
        self.rpc("server/discover", {})

    def send(self, msg):
        self.p.stdin.write((json.dumps(msg) + "\n").encode())
        self.p.stdin.flush()

    def rpc(self, method, params):
        self.next_id += 1
        rid = self.next_id
        params = dict(params, _meta={"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                                     "io.modelcontextprotocol/clientInfo": {"name": "desert-ngfx", "version": "1"},
                                     "io.modelcontextprotocol/clientCapabilities": {"elicitation": {"form": {}}}})
        self.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
        while True:
            line = self.p.stdout.readline()
            if not line:
                raise RuntimeError("ngfx-mcp closed the pipe")
            msg = json.loads(line)
            if msg.get("id") == rid:
                if "error" in msg:
                    raise RuntimeError(json.dumps(msg["error"])[:2000])
                return msg["result"]

    def call(self, tool, args=None):
        r = self.rpc("tools/call", {"name": "ngfx_mcp.call_tool", "arguments": {"tool_name": tool, "arguments": args or {}}})
        self.last = r
        if r.get("structuredContent") is not None:
            return r["structuredContent"]
        text = "".join(c.get("text", "") for c in r.get("content", []))
        try:
            return json.loads(text)
        except ValueError:
            return {"text": text, "isError": r.get("isError")}

    def read_resource(self, uri):
        r = self.rpc("resources/read", {"uri": uri})
        return r["contents"][0]

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=30)
        except Exception:
            self.p.kill()


def event_tree(client, capture):
    cache = capture + ".events.json"
    if os.path.exists(cache) and os.path.getmtime(cache) > os.path.getmtime(capture):
        return json.load(open(cache))
    tree = client.call("graphics_debugging_replay.get_event_info", {})
    json.dump(tree, open(cache, "w"))
    return tree


def open_capture(capture):
    c = Client()
    r = c.call("graphics_debugging_replay.open_capture", {"capture_file_path": capture})
    if not r.get("is_open"):
        raise RuntimeError(f"open_capture: {r.get('state')} {r.get('last_error') or r.get('message')}")
    return c


def flat_events(tree):
    out = []
    stack = list(reversed(tree["events"]))
    while stack:
        e = stack.pop()
        out.append(e)
        stack.extend(reversed(e.get("children", [])))
    return out


def passes(tree):
    """[(frame, depth, start, end, name)] from the marker infos; the frame is that of the marker's first event."""
    frame_of = {e["event_index"]: e.get("frame_index") for e in flat_events(tree)}
    rows = []
    for m in tree.get("perf_marker_infos", []):
        rows.append((frame_of.get(m["start_index"]), m.get("depth", 0), m["start_index"], m["end_index"], m["name"]))
    rows.sort(key=lambda r: r[2])
    return rows


FORMATS = {  # Vulkan format -> (numpy dtype, channels)
    "R8G8B8A8_UNORM": ("u1", 4), "B8G8R8A8_UNORM": ("u1", 4), "R8G8B8A8_SRGB": ("u1", 4), "B8G8R8A8_SRGB": ("u1", 4),
    "R8_UNORM": ("u1", 1), "R8G8_UNORM": ("u1", 2),
    "R16G16B16A16_FLOAT": ("f2", 4), "R16G16_FLOAT": ("f2", 2), "R16_FLOAT": ("f2", 1),
    "R32G32B32A32_FLOAT": ("f4", 4), "R32G32_FLOAT": ("f4", 2), "R32_FLOAT": ("f4", 1), "D32_FLOAT": ("f4", 1),
    "B10G11R11_UFLOAT_PACK32": ("r11", 3),
}


def decode(raw, fmt, w, h):
    import numpy as np
    dt, ch = FORMATS[fmt]
    if dt == "r11":
        v = np.frombuffer(raw, "<u4")[: w * h]
        def f(bits, mant):  # unsigned small float: 5-bit exponent, `mant`-bit mantissa
            e = (bits >> mant) & 31
            m = bits & ((1 << mant) - 1)
            return np.where(e == 0, m / (1 << mant) * 2.0 ** -14, (1 + m / (1 << mant)) * 2.0 ** (e.astype(np.int32) - 15))
        a = np.stack([f(v & 0x7FF, 6), f((v >> 11) & 0x7FF, 6), f((v >> 22) & 0x3FF, 5)], -1)
    else:
        a = np.frombuffer(raw, "<" + dt)[: w * h * ch].astype(np.float64).reshape(h, w, ch)
        if dt == "u1":
            a = a / 255.0
    return a.reshape(h, w, -1)[..., :3]


def go_online(c):
    args = {"tool_name": "graphics_debugging_replay.go_online", "arguments": {}}
    r = c.rpc("tools/call", {"name": "ngfx_mcp.call_tool", "arguments": args})
    if r.get("resultType") == "input_required":
        r = c.rpc("tools/call", {"name": "ngfx_mcp.call_tool", "arguments": args, "requestState": r["requestState"],
                                 "inputResponses": {k: {"action": "accept", "content": {"approved": True}}
                                                    for k in r["inputRequests"]}})
    st = c.call("graphics_debugging_replay.get_capture_status", {})
    if not st.get("live_replay_active"):
        raise RuntimeError("go_online failed: " + json.dumps(r)[:800])


def pass_outputs(c, ev, start, end):
    """[(name, image, format)] written by the last draw or dispatch inside [start, end], and that event."""
    work = [i for i in range(end, start - 1, -1) if i in ev and
            {"Draw", "Dispatch"} & set(ev[i].get("event_type_flags", []))]
    if not work:
        return None, []
    e = work[0]
    st = c.call("graphics_debugging_replay.get_api_inspector_state", {"event_index": e})
    outs = []
    for a in (st.get("output_state") or {}).get("attachments", []):
        v = a.get("image_view", {})
        if "Color" in v.get("aspects", {}).get("aspects", []):
            outs.append((a.get("name") or a.get("target"), v["image"], v["format"]))
    for sh in (st.get("shader_state") or {}).get("bound_shaders", []):
        ss = c.call("graphics_debugging_replay.get_api_inspector_shader_state", {"event_index": e, "bound_shader": sh["id"]})
        for b in ss.get("bindings", []):
            if b.get("type") == "Storage Image":
                for res in b.get("resources", []):
                    im = res.get("image", {})
                    if im.get("image_type") == "Image 2D":
                        outs.append((b["name"], im["image"], im["format"]))
    return e, outs


def read_region(c, e, image, fmt, frac):
    import base64
    info = c.call("graphics_debugging_replay.get_resource_info", {"object": image})
    ext = json.dumps(info)
    import re
    w = int(re.search(r'"width": (\d+)', ext).group(1))
    h = int(re.search(r'"height": (\d+)', ext).group(1))
    x0, y0 = min(int(frac[0] * w), w - 1), min(int(frac[1] * h), h - 1)  # 1-texel-high images (luminance) too
    x1, y1 = max(int(frac[2] * w), x0 + 1), max(int(frac[3] * h), y0 + 1)
    r = c.call("graphics_debugging_replay.get_image_subresource_data", {
        "event_index": e, "image": image, "aspect": "color",
        "region": {"offset": {"x": x0, "y": y0}, "extent": {"width": x1 - x0, "height": y1 - y0}}})
    if "uri" not in r:
        raise RuntimeError(json.dumps(r)[:400])
    blob = c.read_resource(r["uri"])
    raw = base64.b64decode(blob["blob"]) if "blob" in blob else blob["text"].encode("latin1")
    return decode(raw, fmt, x1 - x0, y1 - y0)


def save_png(folder, name, frame, img):
    """--dump: the region of one output as an 8-bit PNG (values above 1 rolled off x/(1+x)) to LOOK at."""
    import re
    import numpy as np
    from PIL import Image
    os.makedirs(folder, exist_ok=True)
    v = np.where(img > 1.0, img / (1.0 + img), img).clip(0, 1)
    if v.shape[-1] < 3:
        v = np.repeat(v[..., :1], 3, -1)
    safe = re.sub(r"[^\w.#-]+", "_", name)[:120]
    Image.fromarray((v * 255).astype(np.uint8)).save(os.path.join(folder, f"{safe}-f{frame}.png"))


def passdiff(capture, fa, fb, frac, grep, out_path=None, dump=None):
    """Writes a checkable artifact: a header naming the capture, frames and region, one line per output image,
    `SKIP` for every format it cannot read, and a `first:` line - the first pass whose changed-pixel share passes
    limits.PASSDIFF_FIRST_HOT (where a frame-to-frame flicker is born). The guard reads the header (AUDIT-3 #2)."""
    import numpy as np
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import limits
    sink = open(out_path, "w", encoding="utf-8") if out_path else None
    def emit(line):
        if sink:
            sink.write(line + "\n")
            sink.flush()
        else:
            print(line, flush=True)
    c = open_capture(capture)
    tree = event_tree(c, capture)
    ev = {e["event_index"]: e for e in flat_events(tree)}
    rows = [r for r in passes(tree) if r[1] == 0]
    def by_frame(f):
        seen, out = {}, []
        for r in rows:
            if r[0] == f:
                k = (r[4], seen.get(r[4], 0))
                seen[r[4]] = k[1] + 1
                out.append((k, r))
        return out
    pa, pb = by_frame(fa), dict(by_frame(fb))
    go_online(c)
    lines, skipped, first = [], 0, None
    for k, ra in pa:
        if grep and grep not in k[0].lower() or k not in pb:
            continue
        rb = pb[k]
        try:
            ea, oa = pass_outputs(c, ev, ra[2], ra[3])
            eb, ob = pass_outputs(c, ev, rb[2], rb[3])
            for (n, ia, fmt), (_, ib, _) in zip(oa, ob):
                if fmt not in FORMATS:
                    skipped += 1
                    lines.append(f"SKIP {k[0]}#{k[1]} {n} {fmt}")
                    continue
                A = read_region(c, ea, ia, fmt, frac)
                B = read_region(c, eb, ib, fmt, frac)
                d = np.abs(A - B).sum(-1)
                m = np.abs(A).sum(-1)
                rel = d.mean() / max(m.mean(), 1e-9)
                hot = float(((d > limits.PASSDIFF_HOT_REL * m) & (m > 1e-4)).mean())
                lines.append(f"{k[0]}#{k[1]} {n} {fmt}: rel {rel:.3f} hot {hot:.3f}")
                if dump:
                    save_png(dump, f"{k[0]}#{k[1]}-{n}", fa, A)
                    save_png(dump, f"{k[0]}#{k[1]}-{n}", fb, B)
                if first is None and hot > limits.PASSDIFF_FIRST_HOT:
                    first = f"{k[0]}#{k[1]} {n} hot {hot:.3f}"
        except Exception as x:
            lines.append(f"{k[0]}#{k[1]}: ERROR {str(x)[:200]}")
    c.close()
    emit(f"# passdiff capture={capture} frames={fa},{fb} region={' '.join(f'{v:g}' for v in frac)} skipped={skipped}")
    emit(f"# rel = mean|A-B|/mean|A|, hot = share of pixels changed > {limits.PASSDIFF_HOT_REL:g} of their value")
    for l in lines:
        emit(l)
    emit(f"first: {first or 'none above ' + format(limits.PASSDIFF_FIRST_HOT, 'g')}")
    if sink:
        sink.close()
        print(f"passdiff -> {out_path}: {len(lines)} lines, skipped {skipped}, first: {first or 'none'}")


def main():
    if len(sys.argv) >= 5 and sys.argv[1] == "passdiff":
        if "--region" not in sys.argv:
            print("passdiff needs --region X0 Y0 X1 Y1 (fractions): name the part of the frame where the defect is seen")
            return 2
        frac = [float(v) for v in sys.argv[sys.argv.index("--region") + 1:][:4]]
        if not all(0.0 <= v <= 1.0 for v in frac) or frac[0] >= frac[2] or frac[1] >= frac[3]:
            # 12-15: pixels given here made every read out of bounds, and Nsight answered "unsupported" 83 times.
            print(f"passdiff --region takes fractions of the image, 0..1, X0 < X1, Y0 < Y1; got {frac}")
            return 2
        grep = sys.argv[sys.argv.index("--grep") + 1].lower() if "--grep" in sys.argv else None
        out = sys.argv[sys.argv.index("--out") + 1] if "--out" in sys.argv else None
        dump = sys.argv[sys.argv.index("--dump") + 1] if "--dump" in sys.argv else None
        passdiff(os.path.abspath(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), frac, grep, out, dump)
        return 0
    if len(sys.argv) >= 3 and sys.argv[1] == "passes":
        capture = os.path.abspath(sys.argv[2])
        c = None
        if not os.path.exists(capture + ".events.json"):
            c = open_capture(capture)
        tree = event_tree(c, capture)
        if c:
            c.close()
        depth = int(sys.argv[sys.argv.index("--depth") + 1]) if "--depth" in sys.argv else None
        grep = sys.argv[sys.argv.index("--grep") + 1].lower() if "--grep" in sys.argv else None
        rows = [r for r in passes(tree) if (depth is None or r[1] == depth) and (grep is None or grep in r[4].lower())]
        print(f"{len(tree['events'])} top events, {len(tree.get('perf_marker_infos', []))} labels, {len(rows)} shown")
        for r in rows:
            print(f"f{r[0]} d{r[1]} {r[2]}..{r[3]} {r[4]}")
        return 0
    if len(sys.argv) >= 3 and sys.argv[1] == "call":
        c = Client()
        out = c.call(sys.argv[2], json.loads(sys.argv[3]) if len(sys.argv) > 3 else {})
        c.close()
        s = json.dumps(out, indent=1)
        if "--out" in sys.argv:
            open(sys.argv[sys.argv.index("--out") + 1], "w").write(s)
            print(f"{len(s)} chars -> file")
        else:
            print(s[:1500])
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
