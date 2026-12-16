"use strict";
// The studio panel page (STUDIO-PANEL package C). Routes, Job, Window, run_progress, parse_build_log, gpu_holder and
// the VIEWS names are scripts/Dev/studio_panel/api.py's. One EventSource on /api/events; a view is re-read when an
// event of one of its topics arrives, never on a timer. Buttons POST /api/jobs; a 409 shows the refusal's own text.
//
// The fields this page draws from the readers beyond the contract's records - the page shows a missing one as
// «нет <поле>», never as an empty success:
//   /api/state   api.NowView (STUDIO-PANEL-UX): chains and recent are [Activity] trees of the progress records,
//                gpu {holder: gpu_holder() | null, chain}, agents [{id, code, type, t0, calls}], disks, windows,
//                sleeps, alerts (what is wrong NOW); the server adds jobs: [Job] and queue: [job id]
//   view run     run_progress() + {dir, tree, scn, code, refs: {frame: reference png path}, lines: [result.txt], log}
//   view profile {code, series: [{name, kind, unit, points: [{run, t, v, red, got, need}]}]}

const LABELS = {  // every api.VIEWS name has its Russian tab label here (selftest.py checks the two agree), plus jobs
  now: "Сейчас", jobs: "Задачи", feed: "Лента", scenarios: "Сценарии", run: "Прогон", pipeline: "Конвейер",
  agents: "Агенты", build: "Сборка", debug: "Отладка", profile: "Профиль", board: "Доска", machine: "Машина",
};
const HINTS = {  // one sentence under the tabs: what the view answers
  now: "Что идёт прямо сейчас и что требует внимания.",
  jobs: "Очередь запусков (прогоны, захваты, сборки): что ждёт, что идёт, чем закончилось. Внизу — запуск вручную.",
  feed: "Что случилось с прошлого просмотра: завершения, отказы, новые отчёты.",
  scenarios: "Все сценарии проверки и итог их последнего прогона. Красное — порог не пройден.",
  run: "Кадры одного прогона рядом с эталоном; стрелки ← → листают.",
  pipeline: "Фичи по стадиям (дизайн → код → проверка → посадка) и сколько попыток потрачено по каждой теме.",
  agents: "Кто из агентов работает сейчас и кто закончил недавно.",
  build: "Последние сборки: что собиралось, зачем, итог и время.",
  debug: "Захваты Nsight, сравнения проходов и выключатели (KO) по сценарию.",
  profile: "Числа сценария по прогонам на графике; красная точка — за порогом.",
  board: "Доска задач — зеркало Notion.",
  machine: "Диски, синие экраны, кто держал видеокарту, место в scratch.",
};
const FIELD_RU = {
  code: "код", type: "роль", t0: "начал", t1: "закончил", outcome: "итог", calls: "действий", last: "последнее действие",
  report: "отчёт", drive: "диск", free_gb: "свободно, ГБ", total_gb: "всего, ГБ", low: "мало места", file: "файл",
  t: "время", t_event: "в журнале", holder: "держал видеокарту", job: "задача", tree: "дерево", log: "лог", why: "зачем",
  head: "коммит", state: "состояние", phase: "этап", n: "сделано", m: "всего", errors: "ошибки", rc: "код выхода",
  minutes: "минут", path: "файл", dir: "папка", verdict: "итог", result: "результат", fails: "красные пороги",
  prev: "прошлый прогон", regressed: "стало хуже", frames: "кадры", stage: "стадия", design: "дизайн", branch: "ветка",
  note: "заметка", packages: "пакеты", chain: "цепочка", runs: "прогоны", tries: "попыток", tries_max: "предел попыток",
  spent: "потрачено", open: "открыта", causes: "причины", status: "статус", who: "кто", zone: "зона", prio: "приоритет",
  upd: "обновлено", gb: "ГБ", app: "программа", items: "события", since: "с момента", since_from: "откуда момент",
  unseen: "новых", live: "Работают сейчас", recent: "Недавно закончили", builds: "Сборки", scenarios: "Сценарии",
  stages: "Стадии", features: "Фичи", topics: "Темы (попытки)", outcomes: "Исходы", disks: "Диски",
  bsods: "Синие экраны (BSOD)", gpu_lock: "Кто держал видеокарту", scratch: "Папки scratch", scratch_gb: "scratch всего, ГБ",
  presentmon: "Замеры PresentMon", sweep: "Очистка scratch", captures: "Захваты Nsight", passdiffs: "Сравнения проходов",
  knockouts: "Выключатели (KO)", base: "база", aftmp: "В S:/aftmp", counts: "По статусам", cards: "Карточки",
  synced: "синхронизировано", queue: "Очередь записей в Notion", header: "заголовок", first: "первая строка",
  queued: "в очереди", batch: "пачка", max_age_h: "предел возраста, ч", oldest_h: "старейшая, ч", line: "строка",
  sent: "отправлена", running: "идёт", p50: "p50, мс", p99: "p99, мс", max: "макс, мс", programs: "программы",
  lock_pid: "pid замка", t_end: "закончил", t_submit: "подана", t_start: "начата", kind: "вид", by: "кем", agent: "агент",
  reason: "причина", wait: "ждёт", got: "есть", need: "нужно", name: "имя", unit: "ед.", series: "ряды",
};
const HIDE = new Set(["id", "cls", "boot", "pid", "params"]);  // internal keys a person never needs on a table
const OUTCOME_RU = {done: "сдал", stuck: "застрял", refused: "отказ", failed: "упал"};
function ru(k) { return FIELD_RU[k] || k; }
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
  deny: ["feed"], feed: ["feed"], profile: ["profile", "debug"], progress: ["now", "build"], power: ["now", "machine"],
};
// progress.STEP_LABELS in its order: the stepper of a landing draws every step, the ones not reached yet grey
// (selftest.py checks names, labels and order against progress.py)
const LAND_STEPS = {
  merge: "Слияние", build: "Сборка", built: "Отметка сборки", ratchet: "Ратчет", accept: "Приёмка", land: "Посадка",
};
const ACT_RU = {  // progress.STATES + the readers' "lost", for an Activity (selftest.py checks the keys)
  running: "идёт", waiting: "ждёт", done: "готово", failed: "провалено", lost: "оборвано",
};
const BANNER = {  // api.STALL_KINDS -> the banner colour above a chain card (selftest.py checks the keys)
  sleep: "yellow", silent: "red", dialog: "red", iconic: "red", lost: "grey",
};
// the progress kinds that run on the GPU: api.KINDS gives them class GPU (selftest.py checks it); the GPU cell names the
// holder's chain from the first of them down, «занята: Ратчет LAND-X › Прогон GRASS-FINAL»
const GPU_KINDS = new Set(["ratchet", "scenario"]);
const PHASE_RU = {"": "начало", configure: "настройка", build: "компиляция", done: "готово"};
const SLEPT = /^СОН(\s|$)/;  // a ratchet item cut by a sleep: replayed by studio.py ratchet, never a red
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

// ---- time: durations, clocks, and the client-side ticking of what runs -----------------------------------------------
function cell(k, ...v) { return h("div", {class: "cell"}, h("div", {class: "k"}, k), h("div", {class: "v wrap"}, ...v)); }
function ago(t) {
  if (!t) return "";
  const m = Math.round((Date.now() / 1000 - t) / 60);
  return m < 1 ? "только что" : m < 60 ? `${m} мин назад` : `${Math.floor(m / 60)} ч ${m % 60} мин назад`;
}
function lasted(t0, t1) { return fmtDur((t1 || Date.now() / 1000) - t0); }
function fmtDur(sec) {
  const s = Math.max(0, Math.round(sec));
  if (s < 60) return `${s} с`;
  const m = Math.floor(s / 60);
  return m < 60 ? `${m} мин` : `${Math.floor(m / 60)} ч ${m % 60} мин`;
}
function clock(t) { return new Date(t * 1000).toTimeString().slice(0, 5); }
// A duration that runs on in the browser between two reads: `value` seconds at wall time `at`, growing (sign 1) or
// shrinking (sign -1). One timer rewrites the text of every such span; nothing is re-read for it.
function tick(value, at, sign) {
  const el = h("span", {class: "tick", "data-tick": value, "data-at": at, "data-sign": sign});
  el.textContent = fmtDur(value + sign * (Date.now() / 1000 - at));
  return el;
}
setInterval(() => {
  const now = Date.now() / 1000;
  for (const el of document.querySelectorAll("[data-tick]"))
    el.textContent = fmtDur(Number(el.dataset.tick) + Number(el.dataset.sign) * (now - Number(el.dataset.at)));
}, 1000);
const ROLE_RU = {architect: "архитектор", engineer: "инженер", fixer: "фиксер", reviewer: "ревьюер",
  acceptance: "приёмка", board: "доска", Explore: "поиск", "general-purpose": "общий", Plan: "план"};

// ---- activities: the progress records of a chain (land > build, ratchet > scenario) as the readers derive them --------
function nodes(root) {  // the tree in pre-order: the root, then each child's subtree in start order
  const out = [];
  const walk = a => { out.push(a); for (const c of a.children || []) walk(c); };
  walk(root);
  return out;
}
function pathTo(roots, id) {  // [root .. the activity `id`], or [] when no chain holds it
  const find = (a, path) => {
    const here = path.concat([a]);
    if (a.id === id) return here;
    for (const c of a.children || []) { const hit = find(c, here); if (hit.length) return hit; }
    return [];
  };
  for (const r of roots || []) { const hit = find(r, []); if (hit.length) return hit; }
  return [];
}
function isLive(a) { return a.state === "running" || a.state === "waiting"; }
function shortTitle(a) {  // "посадка A+B" -> "A+B", "ratchet LAND-X" -> "LAND-X", a scenario -> its code
  const t = String(a.title || "");
  if (a.kind === "scenario") return base(t).replace(/\.scn$/, "");
  const w = t.split(" ");
  return w.length > 1 && [a.kind, String(a.label || "").toLowerCase()].includes(w[0].toLowerCase()) ? w.slice(1).join(" ") : t;
}
function named(a) { return `${a.label || a.kind} ${shortTitle(a)}`.trim(); }
function realReds(a) { return (a.reds || []).filter(r => !SLEPT.test(r.verdict || "")); }
function sleptItems(a) { return (a.reds || []).filter(r => SLEPT.test(r.verdict || "")); }
function runOf(a, item) {  // the run folder of the newest scenario child that played `item`
  const runs = (a.children || []).filter(c => c.kind === "scenario" && c.title === item && c.run_dir);
  return runs.length ? runs[runs.length - 1].run_dir : "";
}
function runLink(dir, text, cls) {
  return dir ? h("a", {class: cls, href: `#run?dir=${encodeURIComponent(dir)}`}, text) : h("span", {class: cls}, text);
}
function bar(n, m) {
  const pct = m > 0 ? Math.max(0, Math.min(100, 100 * n / m)) : 0;
  return h("div", {class: "bar", title: `${n} из ${m}`}, h("i", {style: `width:${pct.toFixed(1)}%`}));
}
function etaText(a, t) {  // "осталось ≈ 4 ч 10 мин (до 13:20)"; eta_s -1 = no history row and no ended item yet
  if (!(a.eta_s >= 0)) return h("span", {class: "muted"}, "осталось: нет истории для оценки");
  return h("span", {class: "eta"}, "осталось ≈ ", tick(a.eta_s, t, -1), ` (до ${clock(t + a.eta_s)})`);
}

// One line per live chain: «Посадка A+B · Сборка 412 из 1630 · Ратчет 12 из 62 · осталось ≈ 4 ч 10 мин (до 13:20) ·
// красных 1»; nothing live = «Машина свободна».
function chainStatus(root, t) {
  const parts = [h("b", {}, named(root))];
  if (root.state === "waiting") parts.push(`ждёт: ${root.wait}`);
  let eta = null, reds = 0, items = false;
  for (const a of nodes(root)) {
    reds += realReds(a).length;
    items = items || a.kind === "ratchet";
    if (!isLive(a)) continue;
    const own = a === root ? "" : `${a.label} `;
    if (a.kind === "build" && a.build && a.build.m) parts.push(`${own}${a.build.n} из ${a.build.m}`);
    else if (a.kind === "build" && a !== root) parts.push(`${a.label}: ${PHASE_RU[(a.build || {}).phase || ""]}`);
    if (a.kind === "ratchet" && a.n) parts.push(`${own}${a.k} из ${a.n}`);
    if (!eta && a.n && a.eta_s >= 0) eta = a;
  }
  if (eta) parts.push(etaText(eta, t));
  if (items) parts.push(h("span", {class: reds ? "red" : "ok"}, `красных ${reds}`));
  return parts.flatMap((p, i) => i ? [h("span", {class: "sep"}, " · "), p] : [p]);
}
function statusLine(st) {
  if (!Array.isArray(st.chains)) return missing("chains в /api/state");
  const t = st.t || Date.now() / 1000;
  const live = st.chains.filter(isLive);
  if (!live.length) return h("span", {class: "ok"}, "Машина свободна");
  return live.flatMap((r, i) => i ? [h("span", {class: "sep"}, "  |  "), ...chainStatus(r, t)] : chainStatus(r, t));
}

// ---- the strip: the status line, then one plain fact per cell ---------------------------------------------------------
function gpuText(g) {  // the holder named by its chain; a bare pid only when the lock's pid writes no progress record
  if (!g || !g.holder) return h("span", {class: "ok"}, "свободна");
  const hold = g.holder;
  const path = hold.record ? pathTo((snap && snap.chains) || [], hold.record) : [];
  const from = path.findIndex(a => GPU_KINDS.has(a.kind));
  const who = path.length ? path.slice(Math.max(0, from)).map(named).join(" › ")
    : hold.record ? (g.chain || []).join(" › ")
    : hold.lock_pid > 0 ? `прогон без записи хода (pid ${hold.lock_pid})` : "";
  return h("span", {class: "st-waiting"}, `занята: ${[who, ...(hold.programs || [])].filter(Boolean).join(", ")}`);
}
function drawStrip() {
  const el = document.getElementById("now-strip");
  el.replaceChildren(h("div", {class: "brand"}, "Oasis"));
  if (!snap) { el.append(h("div", {class: "status"}, "читаю состояние…")); return; }
  if (snap.refused) { el.append(h("div", {class: "status red"}, snap.refused)); return; }
  el.append(h("div", {class: "status", id: "status"}, statusLine(snap)));
  const facts = h("div", {class: "facts"});
  facts.append(cell("Видеокарта", h("span", {id: "gpu"}, gpuText(snap.gpu))));
  const q = jobsInQueue();
  facts.append(cell("Очередь", q.length ? q.slice(0, 3).map(j => h("div", {}, `${KIND_RU[j.kind] || j.kind} ${jobWhat(j)} — `,
    h("span", {class: `st-${j.state}`}, stateText(j)))).concat(q.length > 3 ? [h("a", {href: "#jobs"}, `и ещё ${q.length - 3}`)] : [])
    : h("span", {class: "ok"}, "пусто")));
  const a = Array.isArray(snap.agents) ? snap.agents : [];
  facts.append(cell("Агенты", a.length ? h("a", {href: "#agents"}, `работают ${a.length}`) : h("span", {class: "ok"}, "никого")));
  const low = (snap.disks || []).filter(x => x.low);
  facts.append(cell(low.length ? "Диски — мало места" : "Диски, свободно", (snap.disks || []).map(x =>
    h("span", {class: "disk " + (x.low ? "red" : "")}, `${x.drive} ${Number(x.free_gb).toFixed(0)} ГБ`))));
  const alerts = Array.isArray(snap.alerts) ? snap.alerts.length : 0;
  facts.append(cell("Внимание", alerts ? h("a", {href: "#now", class: "red"}, `${alerts} — см. «Сейчас»`)
    : h("span", {class: "ok"}, "всё спокойно")));
  el.append(facts);
}

// ---- «Сейчас»: what is wrong now, a card per chain, agents, then what ended recently ---------------------------------
function alertText(x) {
  return String(x).replace(/^диск (\S+) ([\d.]+) ГБ < (\d+) ГБ/, "Мало места на диске $1: свободно $2 ГБ, нужно не меньше $3 ГБ");
}
function banners(root) {  // every stall of the chain's activities, above its card: the open one first, then the sleeps
  return nodes(root).flatMap(a => (a.stalls || []).map(st => h("div",
    {class: `banner ${BANNER[st.kind]}`, "data-kind": st.kind, "data-of": a.kind},
    h("b", {}, `${named(a)}: `), st.text || missing(`Stall.text (${st.kind})`))));
}
function stepper(root, t) {
  const got = new Map((root.steps || []).map(s => [s.name, s]));
  return h("ol", {class: "steps"}, Object.entries(LAND_STEPS).map(([name, label]) => {
    const s = got.get(name);
    return h("li", {class: `step st-${s ? s.state : "pending"}`, "data-step": name},
      h("span", {class: "name"}, label),
      h("span", {class: "dur"}, !s ? "" : s.state === "running" ? tick(t - s.t_start, t, 1) : fmtDur(s.t_end - s.t_start)));
  }));
}
function headOf(a, t) {
  return [h("b", {}, named(a)), " · ", h("span", {class: `st-${a.state}`}, a.state === "waiting" && a.wait
    ? `ждёт: ${a.wait}` : ACT_RU[a.state] || a.state), " · ", isLive(a) ? tick(a.elapsed_s, t, 1) : fmtDur(a.elapsed_s),
    a.slept_s > 0 ? h("span", {class: "muted"}, ` (из них сон ${fmtDur(a.slept_s)})`) : ""];
}
function buildBlock(a, t) {
  const b = a.build || {};
  const errors = Array.isArray(b.errors) ? b.errors : [];
  return h("div", {class: "blk", "data-kind": "build"},
    h("div", {}, headOf(a, t), " · ", a.build ? PHASE_RU[b.phase || ""] : missing("хода сборки"),
      b.m ? ` · ${b.n} из ${b.m}` : "", errors.length ? h("span", {class: "red"}, ` · ошибок ${errors.length}`) : ""),
    b.m ? bar(b.n, b.m) : "", errors.slice(0, 3).map(e => h("div", {class: "mono red"}, e)));
}
function ratchetBlock(a, t) {
  return h("div", {class: "blk", "data-kind": "ratchet"},
    h("div", {}, headOf(a, t), " · ", h("span", {class: "kn"}, `${a.k} из ${a.n}`), ` · закрыто ${a.done_n}`,
      isLive(a) ? [" · ", etaText(a, t)] : ""),
    bar(a.done_n, a.n),
    a.item && isLive(a) ? h("div", {class: "item"}, "сейчас ", h("b", {}, base(a.item).replace(/\.scn$/, "")), " · ",
      tick(a.item_elapsed_s, t, 1)) : "",
    h("div", {class: "chips"}, realReds(a).map(r => runLink(runOf(a, r.item),
      `${base(r.item).replace(/\.scn$/, "")}: ${String(r.verdict).split(" ")[0]}`, "chip red")),
    sleptItems(a).map(r => runLink(runOf(a, r.item), `${base(r.item).replace(/\.scn$/, "")}: сон, переигран`, "chip yellow"))));
}
function scenarioBlock(a, t) {
  const f = a.frames || {};
  return h("div", {class: "blk", "data-kind": "scenario"},
    h("div", {}, headOf(a, t), a.run_dir ? [" · ", runLink(a.run_dir, "кадры")] : ""),
    a.line_n ? h("div", {class: "line"}, `шаг ${a.line_k} из ${a.line_n}: `,
      h("code", {title: a.line}, a.line.length > 80 ? a.line.slice(0, 80) + "…" : a.line)) : "",
    f.m ? [h("div", {class: "frames-n"}, `кадры ${f.n} из ${f.m}` + (f.last ? `, последний ${f.last}` : "")), bar(f.n, f.m)] : "");
}
const BLOCKS = {build: buildBlock, ratchet: ratchetBlock, scenario: scenarioBlock};  // land: its stepper is its block
function chainCard(root, t) {
  const shown = nodes(root).filter(a => BLOCKS[a.kind] && (a === root || isLive(a)));
  return [...banners(root), h("section", {class: `card chain st-${root.state}`, "data-root": root.id, "data-kind": root.kind},
    h("h3", {}, headOf(root, t), root.job ? [" · задача ", h("a", {href: "#jobs"}, root.job)] : ""),
    root.kind === "land" ? stepper(root, t) : "",
    shown.filter(a => a !== root || root.kind !== "land").map(a => BLOCKS[a.kind](a, t)))];
}
function recentRows(st) {  // ended chains and Oasis jobs, one list by time; a job that started a chain is that chain's row
  const roots = Array.isArray(st.recent) ? st.recent : [];
  const joined = new Set(roots.map(r => r.job).filter(Boolean));
  const rows = roots.map(r => ({t: r.t_end || r.t_start, kind: r.kind, el: r}))
    .concat((st.jobs || []).filter(j => TERMINAL.has(j.state) && !joined.has(j.id))
      .map(j => ({t: j.t_end || j.t_start || j.t_submit, kind: "job", el: j})));
  return rows.sort((p, q) => q.t - p.t).slice(0, 15);
}
function recentRow(row) {
  if (row.kind === "job") {
    const j = row.el;
    return h("tr", {"data-kind": "job"}, h("td", {}, ago(row.t)), h("td", {}, `Задача: ${KIND_RU[j.kind] || j.kind} ${jobWhat(j)}`),
      h("td", {class: `st-${j.state}`}, j.run_dir ? runLink(j.run_dir,
        j.state === "failed" ? "пороги не прошли — кадры" : j.state === "done" ? "прошёл — кадры" : STATE_RU[j.state] || j.state)
        : stateText(j)), h("td", {}, j.t_start ? lasted(j.t_start, j.t_end) : ""));
  }
  const a = row.el;
  const kids = nodes(a).slice(1).filter(c => c.kind !== "scenario").map(c => c.kind === "build"
    ? `${c.label} ${ACT_RU[c.state] || c.state}${c.build && c.build.m ? ` ${c.build.n} из ${c.build.m}` : ""}`
    : `${c.label} ${c.done_n} из ${c.n}`);
  const reds = nodes(a).reduce((s, c) => s + realReds(c).length, 0);
  return h("tr", {"data-kind": a.kind}, h("td", {}, ago(row.t)),
    h("td", {}, h("b", {}, named(a)), kids.length ? h("span", {class: "muted"}, ` · ${kids.join(" · ")}`) : "",
      a.job ? h("span", {class: "muted"}, ` · задача ${a.job}`) : ""),
    h("td", {class: `st-${a.state}`}, ACT_RU[a.state] || a.state,
      nodes(a).some(c => c.kind === "ratchet") ? `, красных ${reds}` : ""),
    h("td", {}, fmtDur(a.elapsed_s)));
}
function viewNow(main, st) {
  const box = (title, ...kids) => h("section", {class: "card"}, h("h3", {}, title), ...kids);
  const t = st.t || Date.now() / 1000;
  const alerts = (st.alerts || []).map(alertText);
  main.append(box("Требует внимания", alerts.length ? h("ul", {id: "alerts"}, alerts.map(x => h("li", {class: "red"}, x)))
    : h("p", {class: "ok", id: "alerts"}, "Ничего: сейчас всё в порядке.")));

  if (!Array.isArray(st.chains)) main.append(missing("chains в /api/state"));
  else if (!st.chains.length) main.append(h("p", {class: "ok"}, "Ничего не идёт: ни посадки, ни сборки, ни ратчета."));
  else for (const root of st.chains) main.append(...chainCard(root, t));

  const agents = st.agents || [];
  main.append(box(`Агенты за работой (${agents.length})`, agents.length ? h("div", {class: "chips", id: "agents"},
    agents.map(x => h("span", {class: "chip"}, h("b", {}, x.code || x.id), ` · ${ROLE_RU[x.type] || x.type || ""}`,
      x.t0 ? ` · ${lasted(x.t0)}` : "", ` · действий ${x.calls ?? 0}`)))
    : h("p", {class: "ok"}, "Никто не работает.")));

  const rows = recentRows(st);
  main.append(box("Недавно", !Array.isArray(st.recent) ? missing("recent в /api/state") : rows.length
    ? h("table", {id: "recent"}, h("tr", {}, ["когда", "что", "итог", "длилось"].map(c => h("th", {}, c))), rows.map(recentRow))
    : h("p", {}, "За сутки ничего не закончилось.")));
}
const KIND_RU = {scenario: "прогон", capture: "захват кадра", build: "сборка", passdiff: "сравнение проходов",
  triage: "разбор прогона", open_capture: "открыть захват", ratchet: "ratchet", board_sync: "доска из Notion"};
function lastText(l) {  // an agent's last call in the agents view (the drill-down, never «Сейчас»)
  if (!l) return "";
  if (typeof l !== "object") return String(l).slice(0, 90);
  const t = `${l.t ? fmtTime(l.t) + " " : ""}${l.tool || ""}${l.cmd ? ": " + l.cmd : ""}`;
  return h("span", {title: t}, t.length > 90 ? t.slice(0, 90) + "…" : t);
}

// ---- generic rendering of a reader's view (the readers name their fields; red marks what is wrong) ------------------
function isBad(o) {
  return o && typeof o === "object" && (o.red === true || o.ok === false || o.verdict === "FAIL"
    || o.state === "failed" || o.state === "refused" || o.state === "lost" || o.low === true);
}
function val(v, key, depth) {
  if (v === null || v === undefined) return "—";
  if (typeof v === "boolean") return v ? "да" : "нет";
  if (typeof v === "number") return /^(t\d?|t_\w+|upd|synced|since)$/.test(key || "") ? (v > 1e9 ? fmtTime(v) : "—")
    : fmtNum(v);
  if (key === "last" && typeof v === "object") return lastText(v);
  if (key === "type" && ROLE_RU[v]) return ROLE_RU[v];
  if (key === "outcome" && OUTCOME_RU[v]) return OUTCOME_RU[v];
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
  const empty = v => v === null || v === undefined || v === "" || v === 0 || (Array.isArray(v) && !v.length);
  for (const r of rows.slice(0, 50)) for (const k of Object.keys(r))
    if (!cols.includes(k) && cols.length < 14 && !(HIDE.has(k) && (r.code || r.path || r.tree))) cols.push(k);
  const shown = cols.filter(c => rows.slice(0, 200).some(r => !empty(r[c])));
  cols.length = 0; cols.push(...shown);
  return h("table", {}, h("tr", {}, cols.map(c => h("th", {}, ru(c))), h("th", {}, "")),
    rows.map(r => h("tr", {class: isBad(r) ? "bad" : ""}, cols.map(c => h("td", {}, val(r[c], c, depth))),
      h("td", {}, rowActions(r)))));
}
function dict(o, depth) {
  return h("dl", {}, Object.entries(o).map(([k, v]) => [h("dt", {}, ru(k)), h("dd", {}, val(v, k, depth))]));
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
  for (const [k, v] of Object.entries(data)) main.append(h("h2", {}, ru(k)), val(v, k, 0));
}

function jobRow(j, pos) {
  const live = !TERMINAL.has(j.state);
  return h("tr", {class: isBad(j) ? "bad" : ""},
    h("td", {}, pos === undefined ? "" : String(pos + 1)), h("td", {class: "mono"}, j.id), h("td", {}, KIND_RU[j.kind] || j.kind),
    h("td", {}, jobWhat(j)), h("td", {class: `st-${j.state}`}, stateText(j)),
    h("td", {}, j.agent || j.by), h("td", {}, fmtTime(j.t_submit)),
    h("td", {}, j.run_dir ? h("a", {href: `#run?dir=${encodeURIComponent(j.run_dir)}`}, base(j.run_dir)) : ""),
    h("td", {class: "red"}, j.dialog || ""),
    h("td", {}, live ? h("button", {onclick: async () => {
      const out = await postJson(`/api/jobs/${j.id}/cancel`, {});
      say(out.refused ? out.refused : `${j.id}: ${stateText(out.job)}`, !!out.refused);
    }}, "Отмена") : "", h("button", {onclick: () => { openLog = {id: j.id, to: 0, done: false, text: ""}; loadLog(); }}, "Лог")));
}
const JOB_HEAD = ["#", "номер", "вид", "что", "состояние", "кто", "подана", "кадры", "окно", ""];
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
  main.append(h("div", {class: "shotlist"}, steps.map((n, i) =>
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

const KIND_CHART = {gpu: "время видеокарты по системам", memory: "память", frame: "время кадра", flicker: "мерцание",
  sharp: "резкость", profile: "профиль"};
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
        svg.append(s("text", {class: "red", x: x(xi.get(p.run)) + 6, y: y(p.v) - 6}, `${sr.name}: ${p.got}, нужно ${p.need}`));
        reds.push([sr.name, p]);
      }
    }
    svg.append(s("text", {x: W - R + 8, y: T + 12 + si * 14, fill: color, style: `fill:${color}`},
      sr.name + (sr.frame ? ` @${sr.frame}` : "")));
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
    main.append(h("h2", {}, `${p.code} · ${KIND_CHART[kind] || kind}, ${group[0].unit || ""} · прогонов ${new Set(group.flatMap(g => g.points.map(x => x.run))).size}`), svg);
    if (reds.length) main.append(h("table", {}, h("tr", {}, ["система", "прогон", "есть", "нужно"].map(c => h("th", {}, c))),
      reds.map(([n, pt]) => h("tr", {class: "bad"}, h("td", {}, n),
        h("td", {}, h("a", {href: `#run?dir=${encodeURIComponent(pt.run)}`}, base(pt.run))),
        h("td", {}, String(pt.got)), h("td", {}, String(pt.need))))));
  }
  const rest = Object.fromEntries(Object.entries(p).filter(([k]) => k !== "series" && k !== "code"));
  main.append(h("div", {id: "act"}));
  for (const [k, v] of Object.entries(rest)) main.append(h("h2", {}, ru(k)), val(v, k, 0));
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
      main.append(h("p", {class: "hint"}, HINTS[route.name] || ""));
      if (route.name === "now") {
        const st = await getJson("/api/state");
        if (st.refused) main.append(h("div", {class: "msg"}, st.refused)); else { snap = st; drawStrip(); viewNow(main, st); }
      }
      else if (route.name === "jobs") await viewJobs(main);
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
