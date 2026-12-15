"use strict";
// The studio panel page (STUDIO-PANEL package C). Routes, Job, Window, run_progress, parse_build_log, gpu_holder and
// the VIEWS names are scripts/Dev/studio_panel/api.py's. One EventSource on /api/events; a view is re-read when an
// event of one of its topics arrives, never on a timer. Buttons POST /api/jobs; a 409 shows the refusal's own text.
//
// The fields this page draws from the readers (package B) beyond the contract's records - the page shows a missing
// one as «нет <поле>», never as an empty success:
//   /api/state   gpu: gpu_holder() | null;  run: run_progress() + {dir, code} | null;  build: parse_build_log() +
//                {tree, why, log} | null;  agents: [{id, code, last}];  disks: [{drive, free_gb, low}];
//                windows: [Window];  bsod: {t, code, job} | null;  alerts: [str];  jobs: [Job];  queue: [job id]
//   view run     run_progress() + {dir, tree, scn, code, refs: {frame: reference png path}, lines: [result.txt], log}
//   view profile {code, series: [{name, kind, unit, points: [{run, t, v, red, got, need}]}]}

const LABELS = {  // every api.VIEWS name has its Russian tab label here (selftest.py checks the two agree), plus jobs
  now: "Сейчас", jobs: "Задачи", feed: "Лента", scenarios: "Сценарии", run: "Прогон", pipeline: "Конвейер",
  agents: "Агенты", build: "Сборка", debug: "Отладка", profile: "Профиль", board: "Доска", machine: "Машина",
};
const DRILL = new Set(["run"]);  // opened from a row, not a tab
const STATE_RU = {  // api.JOB_STATES in Russian; this and TERMINAL are checked against api.py by selftest.py
  queued: "в очереди", held: "отложена", waiting: "ждёт", running: "идёт", done: "готово", failed: "упала",
  refused: "отказ", cancelled: "отменена", lost: "потеряна",
};
const TERMINAL = new Set(["done", "failed", "refused", "cancelled", "lost"]);
// api.TOPICS -> the views an event of that topic changes ("now" = the strip; selftest.py checks every topic is here)
const TOPIC_VIEWS = {
  job: ["now", "jobs", "feed"], gpu: ["now"], build: ["now", "build"], run: ["now", "run", "scenarios"],
  frame: ["now", "run", "scenarios"], agent: ["now", "agents", "pipeline"], pipeline: ["pipeline"], board: ["board"],
  disk: ["now", "machine"], window: ["now", "machine"], bsod: ["now", "machine"], report: ["feed", "agents"],
  deny: ["feed"], feed: ["feed"], profile: ["profile", "debug"],
};
const PALETTE = ["#6aa8ff", "#5fcf7a", "#f0b53c", "#c792ea", "#4dd0e1", "#ff9e64", "#b0bec5", "#e57373", "#aed581",
  "#9575cd", "#4db6ac", "#ffd54f", "#90a4ae", "#f48fb1", "#81c784"];

let snap = null;           // the last /api/state
let route = {name: "now", q: {}};
let frameAt = 0;           // the run view's current frame index
let openLog = null;        // {id, to, done} of the job log shown in the jobs view

// ---- DOM ------------------------------------------------------------------------------------------------------------
function h(tag, attrs, ...kids) {
  const el = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v === undefined || v === null || v === false) continue;
    if (k.startsWith("on")) el.addEventListener(k.slice(2), v);
    else if (k === "class") el.className = v;
    else el.setAttribute(k, v === true ? "" : v);
  }
  for (const c of kids.flat(Infinity)) {
    if (c === undefined || c === null || c === false) continue;
    el.append(c instanceof Node ? c : String(c));
  }
  return el;
}
const svgNS = "http://www.w3.org/2000/svg";
function s(tag, attrs, ...kids) {
  const el = document.createElementNS(svgNS, tag);
  for (const [k, v] of Object.entries(attrs || {})) el.setAttribute(k, v);
  for (const c of kids) el.append(c instanceof Node ? c : String(c));
  return el;
}
function missing(what) { return h("span", {class: "missing"}, `нет ${what}`); }
function say(text, bad) {
  const m = document.getElementById("msg");
  m.hidden = !text;
  m.className = bad ? "msg" : "msg ok";
  m.textContent = text || "";
}
function fileUrl(path) { return "/api/file?path=" + encodeURIComponent(path); }
function fmtTime(t) {
  if (!t) return "—";
  const d = new Date(t * 1000), now = new Date();
  const hms = d.toTimeString().slice(0, 8);
  return d.toDateString() === now.toDateString() ? hms
    : `${String(d.getMonth() + 1).padStart(2, "0")}-${String(d.getDate()).padStart(2, "0")} ${hms.slice(0, 5)}`;
}
function fmtNum(v) { return Number.isInteger(v) ? String(v) : v.toFixed(Math.abs(v) >= 100 ? 1 : 3); }
function base(path) { return String(path || "").replace(/\\/g, "/").split("/").pop(); }
function isAbs(p) { return typeof p === "string" && /^([A-Za-z]:[\\/]|\/)/.test(p); }

// ---- server ---------------------------------------------------------------------------------------------------------
async function getJson(url) {
  const r = await fetch(url, {cache: "no-store"});
  let body;
  try { body = await r.json(); } catch (e) { return {refused: `HTTP ${r.status}: ответ не JSON (${url})`}; }
  if (!r.ok && !body.refused) body = {refused: `HTTP ${r.status} (${url})`};
  return body;
}
async function postJson(url, body) {
  const r = await fetch(url, {method: "POST", headers: {"Content-Type": "application/json"},
    body: JSON.stringify(body || {})});
  let out;
  try { out = await r.json(); } catch (e) { return {refused: `HTTP ${r.status}: ответ не JSON (${url})`}; }
  if (!r.ok && !out.refused) out = {refused: `HTTP ${r.status} (${url})`};
  return out;
}
async function submit(kind, params, after) {
  const out = await postJson("/api/jobs", {kind, params, after: after || "", by: "page", agent: ""});
  if (out.refused) { say(`${kind}: ${out.refused}`, true); return null; }
  say(`${out.job.id} ${kind}: ${stateText(out.job)}`);
  return out.job;
}

// ---- jobs -----------------------------------------------------------------------------------------------------------
function stateText(job) {
  let t = STATE_RU[job.state] || job.state;
  if (job.state === "waiting" && job.wait) t += `: ${job.wait}`;
  if ((job.state === "refused" || job.state === "failed" || job.state === "lost") && job.reason) t += `: ${job.reason}`;
  return t;
}
function jobWhat(job) {
  const p = job.params || {};
  if (p.scn) return base(p.scn).replace(/\.scn$/, "") + (p.view ? ` · вид ${p.view}` : "")
    + (job.kind === "capture" ? ` · захват ${p.frames} к.` : "");
  if (p.capture) return base(p.capture) + (p.fa ? ` ${p.fa}↔${p.fb}` : "");
  if (p.tree) return base(p.tree) + (p.why ? ` · ${p.why}` : "");
  if (p.run) return `${base(p.run)} ↔ ${base(p.ref)}`;
  return "";
}
function jobsInQueue() {
  if (!snap || !Array.isArray(snap.jobs)) return [];
  const byId = new Map(snap.jobs.map(j => [j.id, j]));
  const q = Array.isArray(snap.queue) ? snap.queue.map(id => byId.get(id)).filter(Boolean) : [];
  const inQ = new Set(q.map(j => j.id));
  const live = snap.jobs.filter(j => !TERMINAL.has(j.state) && !inQ.has(j.id));  // running ones are out of the queue
  return live.concat(q);
}

// ---- the strip ------------------------------------------------------------------------------------------------------
function cell(k, ...v) { return h("div", {class: "cell"}, h("div", {class: "k"}, k), h("div", {class: "v wrap"}, ...v)); }
function drawStrip() {
  const el = document.getElementById("now-strip");
  el.replaceChildren();
  if (!snap) { el.append(cell("связь", missing("снимка /api/state"))); return; }
  if (snap.refused) { el.append(cell("снимок", h("span", {class: "red"}, snap.refused))); return; }
  const has = k => Object.prototype.hasOwnProperty.call(snap, k);

  const g = snap.gpu;
  const gpu = !has("gpu") ? missing("gpu") : g === null ? h("span", {class: "st-done"}, "свободен")
    : h("span", {class: "st-waiting"}, [g.lock_pid ? `lock pid ${g.lock_pid}` : "", ...(g.programs || [])]
      .filter(Boolean).join(" · "));
  const r = snap.run;
  const run = !has("run") ? missing("run") : r === null ? "" :
    h("a", {href: `#run?dir=${encodeURIComponent(r.dir)}`}, ` ${r.code || base(r.dir)} ${r.n}/${r.m} ${r.last || ""}`);
  el.append(cell("GPU", gpu, run));

  const b = snap.build;
  el.append(cell("Сборка", !has("build") ? missing("build") : b === null ? h("span", {class: "st-done"}, "нет") :
    h("a", {href: "#build", class: b.errors && b.errors.length ? "red" : ""},
      `${base(b.tree)} ${b.phase || "?"} ${b.n}/${b.m}` + (b.errors && b.errors.length ? ` · ошибок ${b.errors.length}` : "")
      + (b.rc !== null && b.rc !== undefined ? ` · rc ${b.rc}` : ""))));

  const q = jobsInQueue();
  el.append(cell(`Очередь (${q.length})`, q.length ? q.map(j =>
    h("div", {}, h("span", {class: "chip"}, j.kind), `${jobWhat(j)} — `,
      h("span", {class: `st-${j.state}`}, stateText(j)))) : h("span", {class: "st-done"}, "пусто")));

  const a = snap.agents;
  el.append(cell(`Агенты (${Array.isArray(a) ? a.length : "?"})`, !Array.isArray(a) ? missing("agents") :
    a.slice(0, 4).map(x => h("div", {}, h("a", {href: `#agents?id=${encodeURIComponent(x.id)}`}, x.code || x.id),
      x.last ? ` · ${(typeof x.last === "object" ? `${x.last.t || ""} ${x.last.tool || ""} ${x.last.cmd || ""}` : String(x.last)).slice(0, 60)}` : ""))));

  const d = snap.disks;
  el.append(cell("Диски", !Array.isArray(d) ? missing("disks") : d.map(x =>
    h("span", {class: "disk " + (x.low ? "red" : "")}, `${x.drive} ${Number(x.free_gb).toFixed(1)} ГБ`))));

  const w = snap.windows;
  const dialogs = Array.isArray(w) ? w.filter(x => x.dialog) : null;
  el.append(cell("Окна", dialogs === null ? missing("windows") : dialogs.length ? dialogs.map(x =>
    h("div", {class: "red"}, `${x.process}: «${x.title}»`)) : h("span", {class: "st-done"}, "нет")));

  const bs = snap.bsod;
  el.append(cell("BSOD", !has("bsod") ? missing("bsod") : bs === null ? h("span", {class: "st-done"}, "нет") :
    h("a", {href: "#machine", class: "red"}, `${fmtTime(bs.t)} ${bs.code || ""}${bs.job ? " · " + bs.job : ""}`)));

  if (Array.isArray(snap.alerts) && snap.alerts.length)
    el.append(cell("Тревоги", snap.alerts.map(x => h("div", {class: "red"}, x))));
  else if (!Array.isArray(snap.alerts)) el.append(cell("Тревоги", missing("alerts")));
}

// ---- generic rendering of a reader's view (the readers name their fields; red marks what is wrong) ------------------
function isBad(o) {
  return o && typeof o === "object" && (o.red === true || o.ok === false || o.verdict === "FAIL"
    || o.state === "failed" || o.state === "refused" || o.state === "lost" || o.low === true);
}
function val(v, key, depth) {
  if (v === null || v === undefined) return "—";
  if (typeof v === "boolean") return v ? "да" : "нет";
  if (typeof v === "number") return (key === "t" || /^t_/.test(key || "")) && v > 1e9 ? fmtTime(v) : fmtNum(v);
  if (typeof v === "string") {
    if (isAbs(v) && /\.(png|jpe?g)$/i.test(v)) return h("a", {href: fileUrl(v), target: "_blank"},
      h("img", {class: "thumb", src: fileUrl(v), alt: base(v), loading: "lazy"}));
    if (isAbs(v) && /[\\/]scn-[^\\/]+$/.test(v)) return h("a", {href: `#run?dir=${encodeURIComponent(v)}`}, base(v));
    if (isAbs(v)) return h("a", {href: fileUrl(v), target: "_blank", onclick: () => markSeen(key, v)}, base(v));
    const span = h("span", {class: /^FAIL/.test(v) ? "red" : "", title: v.length > 160 ? v : null},
      v.length > 160 ? v.slice(0, 160) + "…" : v);
    return span;
  }
  if (Array.isArray(v)) return depth > 2 ? h("code", {}, JSON.stringify(v).slice(0, 200)) : list(v, depth + 1);
  return depth > 2 ? h("code", {}, JSON.stringify(v).slice(0, 200)) : dict(v, depth + 1);
}
function list(arr, depth) {
  if (!arr.length) return h("span", {class: "st-done"}, "пусто");
  if (arr.every(x => x && typeof x === "object" && !Array.isArray(x))) return table(arr, depth);
  return h("div", {}, arr.map(x => h("div", {}, val(x, "", depth))));
}
function table(rows, depth) {
  const cols = [];
  for (const r of rows.slice(0, 50)) for (const k of Object.keys(r)) if (!cols.includes(k) && cols.length < 14) cols.push(k);
  return h("table", {}, h("tr", {}, cols.map(c => h("th", {}, c)), h("th", {}, "")),
    rows.map(r => h("tr", {class: isBad(r) ? "bad" : ""}, cols.map(c => h("td", {}, val(r[c], c, depth))),
      h("td", {}, rowActions(r)))));
}
function dict(o, depth) {
  return h("dl", {}, Object.entries(o).map(([k, v]) => [h("dt", {}, k), h("dd", {}, val(v, k, depth))]));
}
function markSeen(key, value) {
  if (key === "report") postJson("/api/seen", {kind: "report", key: value});
}

// ---- actions --------------------------------------------------------------------------------------------------------
// A form under the view's header: fields [name, label, value]; the button submits one job of `kind`.
function actForm(kind, title, fixed, fields) {
  const inputs = fields.map(([name, label, value]) => [name, h("input", {name, value: value || "", placeholder: label,
    size: Math.max(8, Math.min(48, (value || label).length + 2))})]);
  const form = h("form", {class: "act", onsubmit: async e => {
    e.preventDefault();
    const params = Object.assign({}, fixed);
    for (const [name, input] of inputs) if (input.value.trim() !== "") params[name] = input.value.trim();
    await submit(kind, params);
  }}, h("label", {}, title), inputs.map(([name, input]) => input), h("button", {type: "submit"}, "Пуск"));
  return form;
}
function showAct(form) {
  const slot = document.getElementById("act");
  if (slot) slot.replaceChildren(form);
}
function rowActions(r) {
  const out = [];
  if (r.scn && r.tree) {
    out.push(h("button", {onclick: () => submit("scenario", {tree: r.tree, scn: r.scn})}, "Прогнать"));
    out.push(h("button", {onclick: () => showAct(actForm("scenario", `Вид для ${base(r.scn)}:`,
      {tree: r.tree, scn: r.scn}, [["view", "режим вида (View mode: …)", ""]]))}, "Вид…"));
  }
  if (typeof r.capture === "string" && /\.ngfx-capture$/i.test(r.capture)) {
    out.push(h("button", {onclick: () => submit("open_capture", {capture: r.capture})}, "Открыть захват"));
    out.push(h("button", {onclick: () => showAct(actForm("passdiff", `passdiff ${base(r.capture)}:`, {capture: r.capture},
      [["fa", "кадр A", "0"], ["fb", "кадр B", "1"], ["region", "X0 Y0 X1 Y1", ""],
        ["out", "файл вывода", r.capture.replace(/\.ngfx-capture$/i, "") + "-passdiff.txt"], ["grep", "фильтр", ""]]))},
      "passdiff…"));
  }
  if (typeof r.dir === "string" && /[\\/]scn-[^\\/]+$/.test(r.dir)) {
    out.push(h("button", {onclick: () => showAct(actForm("triage", `triage ${base(r.dir)} против:`, {run: r.dir},
      [["ref", "папка прогона-эталона", ""]]))}, "Triage…"));
  }
  return out;
}

// ---- views ----------------------------------------------------------------------------------------------------------
async function viewGeneric(name, main) {
  const qs = new URLSearchParams(route.q).toString();
  const data = await getJson(`/api/view/${name}` + (qs ? `?${qs}` : ""));
  if (data.refused) { main.append(h("div", {class: "msg"}, data.refused)); return; }
  for (const [k, v] of Object.entries(data)) main.append(h("h2", {}, k), val(v, k, 0));
}

function jobRow(j, pos) {
  const live = !TERMINAL.has(j.state);
  return h("tr", {class: isBad(j) ? "bad" : ""},
    h("td", {}, pos === undefined ? "" : String(pos + 1)), h("td", {class: "mono"}, j.id), h("td", {}, j.kind),
    h("td", {}, jobWhat(j)), h("td", {class: `st-${j.state}`}, stateText(j)),
    h("td", {}, j.agent || j.by), h("td", {}, fmtTime(j.t_submit)),
    h("td", {}, j.run_dir ? h("a", {href: `#run?dir=${encodeURIComponent(j.run_dir)}`}, base(j.run_dir)) : ""),
    h("td", {class: "red"}, j.dialog || ""),
    h("td", {}, live ? h("button", {onclick: async () => {
      const out = await postJson(`/api/jobs/${j.id}/cancel`, {});
      say(out.refused ? out.refused : `${j.id}: ${stateText(out.job)}`, !!out.refused);
    }}, "Отмена") : "", h("button", {onclick: () => { openLog = {id: j.id, to: 0, done: false, text: ""}; loadLog(); }}, "Лог")));
}
const JOB_HEAD = ["#", "id", "вид", "что", "состояние", "кто", "подана", "прогон", "окно", ""];
async function viewJobs(main) {
  const st = await getJson("/api/state");
  if (st.refused) { main.append(h("div", {class: "msg"}, st.refused)); return; }
  snap = st; drawStrip();
  const q = jobsInQueue();
  const held = (st.jobs || []).filter(j => j.state === "held");
  main.append(h("h2", {}, `Очередь (${q.length})`),
    held.length ? h("button", {onclick: async () => {
      const out = await postJson("/api/jobs/resume", {});
      say(out.refused ? out.refused : `продолжены: ${(out.resumed || []).join(", ") || "нет"}`, !!out.refused);
    }}, `Продолжить отложенные (${held.length})`) : "",
    h("table", {}, h("tr", {}, JOB_HEAD.map(c => h("th", {}, c))), q.map((j, i) => jobRow(j, i))));
  const ended = (st.jobs || []).filter(j => TERMINAL.has(j.state)).sort((a, b) => b.t_submit - a.t_submit).slice(0, 30);
  main.append(h("h2", {}, "Завершённые"),
    h("table", {}, h("tr", {}, JOB_HEAD.map(c => h("th", {}, c))), ended.map(j => jobRow(j))));
  main.append(h("h2", {}, "Запустить"),
    actForm("scenario", "Прогнать:", {}, [["tree", "дерево", ""], ["scn", "сценарий .scn", ""], ["view", "вид (необяз.)", ""]]),
    actForm("build", "Сборка:", {}, [["tree", "дерево", ""], ["log", "файл лога", ""], ["why", "зачем", ""]]),
    actForm("ratchet", "Ratchet:", {}, [["tree", "дерево", ""]]),
    actForm("board_sync", "Доска из Notion:", {}, []));
  main.append(h("pre", {class: "log", id: "joblog", hidden: !openLog}, openLog ? openLog.text : ""));
}
async function loadLog() {
  if (!openLog) return;
  const out = await getJson(`/api/jobs/${openLog.id}/log?from=${openLog.to}`);
  if (out.refused) { say(out.refused, true); return; }
  openLog.text += out.text; openLog.to = out.to; openLog.done = out.done;
  const pre = document.getElementById("joblog");
  if (pre) { pre.hidden = false; pre.textContent = `${openLog.id}\n` + openLog.text; pre.scrollTop = pre.scrollHeight; }
}

async function viewRun(main) {
  if (!route.q.dir) { main.append(h("div", {class: "msg"}, "прогон: нужен ?dir=<папка scn-*>")); return; }
  const r = await getJson(`/api/view/run?dir=${encodeURIComponent(route.q.dir)}`);
  if (r.refused) { main.append(h("div", {class: "msg"}, r.refused)); return; }
  const steps = r.steps || [];
  const shot = new Set(r.shot || []);
  frameAt = Math.min(Math.max(frameAt, 0), Math.max(steps.length - 1, 0));
  main.append(h("h2", {}, `${r.code || base(r.dir)} · ${base(r.dir)} · ${r.n}/${r.m}`),
    h("div", {class: r.verdict === "FAIL" ? "red" : r.verdict === "PASS" ? "st-running" : "st-waiting"},
      r.result || "идёт"));
  main.append(h("div", {class: "steps"}, steps.map((n, i) =>
    h("span", {class: (shot.has(n) ? "shot " : "") + (i === frameAt ? "cur" : "")},
      h("a", {href: "javascript:void 0", onclick: () => { frameAt = i; render(); }}, n)))));
  if (steps.length) {
    const name = steps[frameAt];
    const ref = r.refs ? r.refs[name] : undefined;
    main.append(h("div", {},
      h("button", {onclick: () => { frameAt = Math.max(0, frameAt - 1); render(); }}, "←"), ` ${frameAt + 1}/${steps.length} `,
      h("button", {onclick: () => { frameAt = Math.min(steps.length - 1, frameAt + 1); render(); }}, "→")));
    main.append(h("div", {class: "frames"},
      h("figure", {}, shot.has(name) ? h("img", {src: fileUrl(`${r.dir}/${name}.png`), alt: name})
        : h("div", {class: "st-waiting"}, "ещё не снят"), h("figcaption", {}, name)),
      h("figure", {}, !r.refs ? missing("refs в виде run") : ref ? h("img", {src: fileUrl(ref), alt: base(ref)})
        : h("div", {class: "st-done"}, "эталона у кадра нет"), h("figcaption", {}, ref ? `эталон · ${base(ref)}` : "эталон"))));
  }
  main.append(h("div", {id: "act"}));
  if (r.tree && r.scn) {
    main.append(h("div", {},
      h("button", {onclick: () => submit("scenario", {tree: r.tree, scn: r.scn})}, "Прогнать снова"),
      h("button", {onclick: () => showAct(actForm("scenario", "Вид:", {tree: r.tree, scn: r.scn},
        [["view", "режим вида (View mode: …)", ""]]))}, "Вид…"),
      h("button", {onclick: () => showAct(actForm("capture", "Захват на кадре N:", {tree: r.tree, scn: r.scn},
        [["frames", "кадров (≥ 2)", "2"], ["scene", "сцена", ""], ["region", "X0 Y0 X1 Y1", "0 0 1 1"]]))}, "Захват…"),
      h("button", {onclick: () => showAct(actForm("triage", "Triage против:", {run: r.dir},
        [["ref", "папка прогона-эталона", ""]]))}, "Triage…")));
  } else main.append(missing("tree/scn в виде run: кнопки прогона не построить"));
  if (Array.isArray(r.lines)) main.append(h("h2", {}, "result.txt"),
    h("pre", {class: "log"}, r.lines.map(l => h("div", {class: /^FAIL/.test(l) ? "red" : ""}, l))));
  if (typeof r.log === "string") main.append(h("h2", {}, "editor.log"), h("pre", {class: "log"}, r.log));
}

function chart(series) {
  const W = 1100, H = 300, L = 56, R = 190, T = 16, B = 30;
  const runs = [...new Map(series.flatMap(sr => sr.points).sort((a, b) => a.t - b.t).map(p => [p.run, p.t])).keys()];
  const xi = new Map(runs.map((r, i) => [r, i]));
  const vmax = Math.max(1e-6, ...series.flatMap(sr => sr.points.map(p => p.v)));
  const x = i => L + (runs.length > 1 ? i * (W - L - R) / (runs.length - 1) : (W - L - R) / 2);
  const y = v => T + (H - T - B) * (1 - v / vmax);
  const svg = s("svg", {class: "chart", width: W, height: H, viewBox: `0 0 ${W} ${H}`});
  for (let k = 0; k <= 4; k++) {
    const v = vmax * k / 4;
    svg.append(s("line", {class: "axis", x1: L, x2: W - R, y1: y(v), y2: y(v)}), s("text", {x: 4, y: y(v) + 4}, fmtNum(v)));
  }
  runs.forEach((r, i) => {
    if (runs.length <= 12 || i % Math.ceil(runs.length / 12) === 0)
      svg.append(s("text", {x: x(i) - 30, y: H - 10}, base(r).replace(/^scn-/, "")));
  });
  const reds = [];
  series.forEach((sr, si) => {
    const color = PALETTE[si % PALETTE.length];
    const pts = sr.points.filter(p => xi.has(p.run)).sort((a, b) => a.t - b.t);
    svg.append(s("polyline", {fill: "none", stroke: color, "stroke-width": 1.5,
      points: pts.map(p => `${x(xi.get(p.run))},${y(p.v)}`).join(" ")}));
    for (const p of pts) {
      const c = s("circle", {cx: x(xi.get(p.run)), cy: y(p.v), r: p.red ? 4.5 : 2.5, fill: color,
        class: p.red ? "red" : ""});
      c.append(s("title", {}, `${sr.name} ${base(p.run)}: ${fmtNum(p.v)} ${sr.unit || ""}`));
      svg.append(c);
      if (p.red) {
        svg.append(s("text", {class: "red", x: x(xi.get(p.run)) + 6, y: y(p.v) - 6}, `${sr.name} got ${p.got} need ${p.need}`));
        reds.push([sr.name, p]);
      }
    }
    svg.append(s("text", {x: W - R + 8, y: T + 12 + si * 14, fill: color, style: `fill:${color}`}, sr.name));
  });
  return [svg, reds];
}
async function viewProfile(main) {
  main.append(h("form", {class: "act", onsubmit: e => {
    e.preventDefault(); location.hash = `#profile?code=${encodeURIComponent(e.target.code.value.trim())}`;
  }}, h("label", {}, "Код сценария:"), h("input", {name: "code", value: route.q.code || ""}), h("button", {}, "Показать")));
  if (!route.q.code) return;
  const p = await getJson(`/api/view/profile?code=${encodeURIComponent(route.q.code)}`);
  if (p.refused) { main.append(h("div", {class: "msg"}, p.refused)); return; }
  if (!Array.isArray(p.series)) { main.append(missing("series в виде profile")); return; }
  const kinds = [...new Set(p.series.map(sr => sr.kind))];
  for (const kind of kinds) {
    const group = p.series.filter(sr => sr.kind === kind && Array.isArray(sr.points) && sr.points.length);
    if (!group.length) continue;
    const [svg, reds] = chart(group);
    main.append(h("h2", {}, `${p.code} · ${kind}, ${group[0].unit || ""} · прогонов ${new Set(group.flatMap(g => g.points.map(x => x.run))).size}`), svg);
    if (reds.length) main.append(h("table", {}, h("tr", {}, ["система", "прогон", "got", "need"].map(c => h("th", {}, c))),
      reds.map(([n, pt]) => h("tr", {class: "bad"}, h("td", {}, n),
        h("td", {}, h("a", {href: `#run?dir=${encodeURIComponent(pt.run)}`}, base(pt.run))),
        h("td", {}, String(pt.got)), h("td", {}, String(pt.need))))));
  }
  const rest = Object.fromEntries(Object.entries(p).filter(([k]) => k !== "series" && k !== "code"));
  main.append(h("div", {id: "act"}));
  for (const [k, v] of Object.entries(rest)) main.append(h("h2", {}, k), val(v, k, 0));
}

// ---- router ---------------------------------------------------------------------------------------------------------
function parseHash() {
  const [name, qs] = location.hash.replace(/^#/, "").split("?");
  return {name: LABELS[name] ? name : "now", q: Object.fromEntries(new URLSearchParams(qs || ""))};
}
function drawTabs() {
  const nav = document.getElementById("tabs");
  nav.replaceChildren(...Object.keys(LABELS).filter(n => !DRILL.has(n) || n === route.name).map(n =>
    h("a", {href: `#${n}`, class: n === route.name ? "on" : ""}, LABELS[n])));
}
let rendering = null, again = false;
async function render() {  // one render at a time; an event during a render renders once more after it
  if (rendering) { again = true; return rendering; }
  rendering = (async () => {
    const main = h("main", {id: "view"});
    try {
      if (route.name === "jobs") await viewJobs(main);
      else if (route.name === "run") await viewRun(main);
      else if (route.name === "profile") await viewProfile(main);
      else { main.append(h("div", {id: "act"})); await viewGeneric(route.name, main); }
    } catch (e) {
      main.append(h("div", {class: "msg"}, `вид ${route.name}: ${e}`));
    }
    document.getElementById("view").replaceWith(main);
    if (route.name === "jobs" && openLog) loadLog();
  })();
  await rendering;
  rendering = null;
  if (again) { again = false; await render(); }
}
let lastFeed = 0;
function onRoute() {
  const prev = route.name;
  if (prev === "feed" && lastFeed) postJson("/api/seen", {kind: "feed", key: String(lastFeed)});
  route = parseHash();
  if (route.name === "feed") lastFeed = Date.now() / 1000;
  if (route.name !== prev) frameAt = 0;
  drawTabs();
  render();
}

// ---- events ---------------------------------------------------------------------------------------------------------
let stripTimer = 0;
async function refreshStrip() {
  stripTimer = 0;
  snap = await getJson("/api/state");
  drawStrip();
}
let typing = false;  // a view is not redrawn under the owner's cursor: the redraw waits for the input to lose focus
function onEvent(topic, ev) {
  if (topic === "job" && snap && Array.isArray(snap.jobs)) {  // the job's new state is on the strip at once
    const i = snap.jobs.findIndex(j => j.id === ev.data.id);
    if (i >= 0) snap.jobs[i] = ev.data; else snap.jobs.unshift(ev.data);
    drawStrip();
  }
  const views = TOPIC_VIEWS[topic] || [];
  if (views.includes("now") && !stripTimer) stripTimer = setTimeout(refreshStrip, 100);  // a burst = one read
  if (views.includes(route.name)) {
    if (document.activeElement && document.activeElement.tagName === "INPUT") typing = true;
    else render();
  }
  if (openLog && !openLog.done && route.name === "jobs") loadLog();
}
function connect() {
  const es = new EventSource("/api/events");
  for (const topic of Object.keys(TOPIC_VIEWS))
    es.addEventListener(topic, e => onEvent(topic, JSON.parse(e.data)));
  es.onopen = () => { refreshStrip(); render(); };
  es.onerror = () => {  // EventSource reconnects by itself; the strip says the link is down meanwhile
    snap = {refused: "нет связи с сервером панели (/api/events)"}; drawStrip();
  };
}
document.addEventListener("keydown", e => {
  if (route.name !== "run" || e.target.tagName === "INPUT") return;
  if (e.key === "ArrowLeft") { frameAt = Math.max(0, frameAt - 1); render(); }
  if (e.key === "ArrowRight") { frameAt += 1; render(); }
});
document.addEventListener("focusout", e => {
  if (typing && e.target.tagName === "INPUT") { typing = false; render(); }
});
window.addEventListener("hashchange", onRoute);
route = parseHash();
drawTabs();
connect();  // its open draws the strip and the view
