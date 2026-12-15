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

// ---- the strip: one plain sentence per fact, the details are on «Сейчас» ------------------------------------------
function cell(k, ...v) { return h("div", {class: "cell"}, h("div", {class: "k"}, k), h("div", {class: "v wrap"}, ...v)); }
function ago(t) {
  if (!t) return "";
  const m = Math.round((Date.now() / 1000 - t) / 60);
  return m < 1 ? "только что" : m < 60 ? `${m} мин назад` : `${Math.floor(m / 60)} ч ${m % 60} мин назад`;
}
function lasted(t0, t1) {
  const m = Math.round(((t1 || Date.now() / 1000) - t0) / 60);
  return m < 60 ? `${m} мин` : `${Math.floor(m / 60)} ч ${m % 60} мин`;
}
const ROLE_RU = {architect: "архитектор", engineer: "инженер", fixer: "фиксер", reviewer: "ревьюер",
  acceptance: "приёмка", board: "доска", Explore: "поиск", "general-purpose": "общий", Plan: "план"};
function gpuText(g) {
  if (!g || (!g.holder && !(g.runs || []).length)) return h("span", {class: "ok"}, "свободна");
  const who = g.holder ? [g.holder.lock_pid ? `прогон (pid ${g.holder.lock_pid})` : "", ...(g.holder.programs || [])]
    .filter(Boolean).join(", ") : "";
  return h("span", {class: "st-waiting"}, `занята: ${who || "прогон"}`);
}
function buildText(bs) {
  if (!Array.isArray(bs) || !bs.length) return h("span", {class: "ok"}, "не идёт");
  const b = bs[0];
  return h("a", {href: "#build"}, `идёт: ${base(b.tree)}, ${b.phase || "?"} ${b.n}/${b.m}`);
}
function drawStrip() {
  const el = document.getElementById("now-strip");
  el.replaceChildren(h("div", {class: "brand"}, "Oasis"));
  if (!snap) { el.append(cell("связь", "читаю состояние…")); return; }
  if (snap.refused) { el.append(cell("связь", h("span", {class: "red"}, snap.refused))); return; }
  el.append(cell("Видеокарта", gpuText(snap.gpu)));
  el.append(cell("Сборка", buildText(snap.builds)));
  const q = jobsInQueue();
  el.append(cell("Очередь", q.length ? q.slice(0, 3).map(j => h("div", {}, `${KIND_RU[j.kind] || j.kind} ${jobWhat(j)} — `,
    h("span", {class: `st-${j.state}`}, stateText(j)))).concat(q.length > 3 ? [h("a", {href: "#jobs"}, `и ещё ${q.length - 3}`)] : [])
    : h("span", {class: "ok"}, "пусто")));
  const a = Array.isArray(snap.agents) ? snap.agents : [];
  el.append(cell("Агенты", a.length ? h("a", {href: "#agents"}, `работают ${a.length}: ${a.map(x => x.code || x.id).join(", ")}`)
    : h("span", {class: "ok"}, "никого")));
  const low = (snap.disks || []).filter(x => x.low);
  el.append(cell(low.length ? "Диски — мало места" : "Диски, свободно", (snap.disks || []).map(x =>
    h("span", {class: "disk " + (x.low ? "red" : "")}, `${x.drive} ${Number(x.free_gb).toFixed(0)} ГБ`))));
  const alerts = Array.isArray(snap.alerts) ? snap.alerts.length : 0;
  const dialogs = Array.isArray(snap.windows) ? snap.windows.filter(x => x.dialog).length : 0;
  el.append(cell("Внимание", alerts + dialogs ? h("a", {href: "#now", class: "red"}, `${alerts + dialogs} — см. «Сейчас»`)
    : h("span", {class: "ok"}, "всё спокойно")));
}

// ---- «Сейчас»: what runs, what is wrong, what just ended - in sentences -----------------------------------------------
function alertText(x) {
  return String(x).replace(/^диск (\S+) ([\d.]+) ГБ < (\d+) ГБ/, "Мало места на диске $1: свободно $2 ГБ, нужно не меньше $3 ГБ")
    .replace(/^BSOD (\S+) (\S+) (\S+)/, "Синий экран (BSOD) $2 в $3, код $1");
}
function viewNow(main, st) {
  const box = (title, ...kids) => h("section", {class: "card"}, h("h3", {}, title), ...kids);
  const dialogs = (st.windows || []).filter(x => x.dialog);
  const alerts = (st.alerts || []).map(alertText).concat(dialogs.map(x => `Окно-предупреждение: ${x.process} «${x.title}»`));
  main.append(box("Требует внимания", alerts.length ? h("ul", {}, alerts.map(x => h("li", {class: "red"}, x)))
    : h("p", {class: "ok"}, "Ничего: дисков хватает, окон-предупреждений нет, синих экранов не было.")));

  const g = st.gpu || {};
  main.append(box("Видеокарта", h("p", {}, gpuText(g)), (g.runs || []).map(r => h("p", {},
    "Идёт прогон ", h("a", {href: `#run?dir=${encodeURIComponent(r.dir)}`}, r.code || base(r.dir)),
    `: шаг ${r.n} из ${r.m}${r.last ? `, последний кадр ${r.last}` : ""}`))));

  const b = (st.builds || [])[0];
  main.append(box("Сборка", b ? h("p", {}, `Собирается ${base(b.tree)} (${b.why || "без причины"}): ${b.phase || "?"}, ${b.n} из ${b.m}`
    + (b.errors && b.errors.length ? `, ошибок ${b.errors.length}` : "")) : h("p", {class: "ok"}, "Сейчас ничего не собирается.")));

  const agents = st.agents || [];
  main.append(box(`Агенты за работой (${agents.length})`, agents.length ? h("table", {},
    h("tr", {}, ["задача", "роль", "работает", "действий", "последнее действие"].map(c => h("th", {}, c))),
    agents.map(x => h("tr", {}, h("td", {}, h("b", {}, x.code || x.id)), h("td", {}, ROLE_RU[x.type] || x.type || ""),
      h("td", {}, x.t0 ? lasted(x.t0) : ""), h("td", {}, String(x.calls ?? "")),
      h("td", {class: "mono"}, lastText(x.last)))))
    : h("p", {class: "ok"}, "Никто не работает.")));

  const jobs = (st.jobs || []).slice().sort((p, q) => (q.t_submit || 0) - (p.t_submit || 0)).slice(0, 6);
  main.append(box("Последние запуски", jobs.length ? h("table", {},
    h("tr", {}, ["что", "кто", "когда", "итог"].map(c => h("th", {}, c))),
    jobs.map(j => h("tr", {}, h("td", {}, `${KIND_RU[j.kind] || j.kind}: ${jobWhat(j)}`), h("td", {}, j.agent || j.by),
      h("td", {}, ago(j.t_submit)), h("td", {class: `st-${j.state}`},
        j.run_dir ? h("a", {href: `#run?dir=${encodeURIComponent(j.run_dir)}`},
          j.state === "failed" ? "пороги не прошли — кадры" : j.state === "done" ? "прошёл — кадры" : STATE_RU[j.state] || j.state)
          : stateText(j)))))
    : h("p", {}, "Запусков ещё не было.")));

  main.append(box("Диски", h("p", {}, (st.disks || []).map(x =>
    h("span", {class: "disk " + (x.low ? "red" : "")}, `${x.drive} ${Number(x.free_gb).toFixed(1)} ГБ свободно`)))));
}
const KIND_RU = {scenario: "прогон", capture: "захват кадра", build: "сборка", passdiff: "сравнение проходов",
  triage: "разбор прогона", open_capture: "открыть захват", ratchet: "ratchet", board_sync: "доска из Notion"};
function lastText(l) {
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
