"use strict";

const POLICIES = [
  ["strict_quorum_v1", "Strict quorum", "3 bps agreement; withdraws when unsure"],
  ["strict_quorum_adaptive", "Strict quorum, adaptive", "agreement threshold follows volatility"],
  ["optional_priority_failover_v1", "Priority failover", "first fresh, valid feed in a fixed order"],
  ["naive_single_feed_v1", "Naive single feed", "latest feed-a quote, no checks"],
];
const FEED_VARS = ["--feed-a", "--feed-b", "--feed-c"];
const WINDOW_MS = 4000;
const REASON_TEXT = {
  NONE: "in quorum",
  QUORUM_HEALTHY: "all three feeds agree",
  QUORUM_DEGRADED: "only two feeds agree",
  SINGLE_SOURCE_SELECTED: "one feed selected",
  FRESH_NOT_SELECTED: "fresh, not selected",
  NO_AGREEING_QUORUM: "no two feeds agree",
  AMBIGUOUS_QUORUM: "two different pairs agree",
  INSUFFICIENT_CANDIDATES: "too few fresh feeds",
  OUTLIER_RELATIVE_TO_QUORUM: "outlier vs quorum",
  SOURCE_STALE: "stale",
  SOURCE_DISCONNECTED: "disconnected",
  SOURCE_RECOVERING: "recovering",
  SEQUENCE_GAP: "sequence gap",
  SNAPSHOT_EXPIRED: "expired",
  NO_QUOTE: "no quote yet",
};

const $ = (id) => document.getElementById(id);
const state = { index: null, doc: null, pair: null, time: 0, playing: false, last: 0, speed: 1, i: 0, hover: null, cache: new Map() };

function css(name) {
  return getComputedStyle(document.documentElement).getPropertyValue(name).trim();
}

function reasonText(doc, id) {
  const name = doc.reasons[id];
  return REASON_TEXT[name] || name.toLowerCase().replaceAll("_", " ");
}

function scale(pair) {
  return Math.pow(10, pair.decimals);
}

function fmt(pair, ticks) {
  return (ticks / scale(pair)).toFixed(pair.decimals);
}

function bps(value, truth) {
  return (10000 * (value - truth)) / truth;
}

function findIndex(t, time) {
  let lo = 0;
  let hi = t.length - 1;
  if (time <= t[0]) return 0;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    if (t[mid] <= time) lo = mid;
    else hi = mid - 1;
  }
  return lo;
}

async function loadJson(path) {
  const res = await fetch(path);
  if (!res.ok) throw new Error(`${path}: ${res.status}`);
  return res.json();
}

async function loadScenario(name) {
  if (!state.cache.has(name)) state.cache.set(name, loadJson(`data/${name}.json`));
  const doc = await state.cache.get(name);
  state.doc = doc;
  for (const p of doc.pairs) prepare(doc, p);
  const pairSel = $("pair");
  pairSel.replaceChildren(...doc.pairs.map((p, i) => new Option(p.symbol, i)));
  $("description").textContent = doc.description || "";
  $("bps").textContent = doc.error_threshold_bps;
  $("provenance").textContent = `Scenario ${doc.scenario}, seed ${doc.seed}, trace ${doc.trace_id}, config ${doc.config_hash}. Sampled every ${doc.sample_ms} ms after a ${doc.warmup_ms} ms warm-up.`;
  selectPair(0);
}

function prepare(doc, pair) {
  if (pair.prepared) return;
  pair.prefix = {};
  for (const [key] of POLICIES) {
    const q = pair.policies[key].quality;
    const pub = new Int32Array(q.length + 1);
    const bad = new Int32Array(q.length + 1);
    for (let i = 0; i < q.length; i++) {
      pub[i + 1] = pub[i] + (q[i] > 0 ? 1 : 0);
      bad[i + 1] = bad[i] + (q[i] === 2 ? 1 : 0);
    }
    pair.prefix[key] = { pub, bad };
  }
  const s = pair.policies.strict_quorum_v1;
  pair.transitions = [];
  for (let i = 0; i < s.status.length; i++) {
    if (i === 0 || s.status[i] !== s.status[i - 1] || s.reason[i] !== s.reason[i - 1]) {
      pair.transitions.push({ i, t: pair.t_ms[i], status: s.status[i], reason: s.reason[i] });
    }
  }
  pair.prepared = true;
}

function selectPair(i) {
  state.pair = state.doc.pairs[i];
  const t = state.pair.t_ms;
  const slider = $("time");
  slider.min = t[0];
  slider.max = t[t.length - 1];
  const wanted = Number(new URLSearchParams(location.search).get("t"));
  state.time = wanted > 0 ? Math.min(t[t.length - 1], Math.max(t[0], wanted * 1000)) : t[0];
  renderBands();
  renderLog();
  update(true);
}

function faultsForPair() {
  const symbol = state.pair.symbol;
  return state.doc.faults.filter((f) => f.pair === null || f.pair === symbol);
}

function renderBands() {
  const t = state.pair.t_ms;
  const t0 = t[0];
  const span = t[t.length - 1] - t0;
  const spans = faultsForPair().map((f) => {
    const el = document.createElement("span");
    const a = Math.max(f.start_ms, t0);
    const b = Math.min(f.end_ms, t[t.length - 1]);
    el.style.left = `${(100 * (a - t0)) / span}%`;
    el.style.width = `${Math.max(0.4, (100 * (b - a)) / span)}%`;
    if (f.kind === "volatility_regime") el.className = "regime";
    el.title = faultLabel(f);
    return el;
  });
  $("bands").replaceChildren(...spans);
}

function faultLabel(f) {
  const who = f.sources.length ? f.sources.join(" + ") : "market";
  const kind = {
    freeze: "frozen",
    price_offset: "price offset",
    disconnect: "disconnected",
    volatility_regime: "volatility",
    jitter: "jittering",
    rate_freeze: "rates frozen",
  }[f.kind] || f.kind.replaceAll("_", " ");
  const label = f.label && f.label !== f.kind ? ` (${f.label})` : "";
  return `${who}: ${kind}${label}`;
}

function renderLog() {
  const pair = state.pair;
  const items = pair.transitions.map((tr) => {
    const li = document.createElement("li");
    const time = document.createElement("time");
    time.textContent = `${(tr.t / 1000).toFixed(2)} s`;
    const st = document.createElement("span");
    st.className = `s${tr.status}`;
    st.textContent = state.doc.statuses[tr.status];
    const why = document.createElement("span");
    why.textContent = reasonText(state.doc, tr.reason);
    li.append(time, st, why);
    li.dataset.i = tr.i;
    return li;
  });
  $("log").replaceChildren(...items);
}

function buildCards() {
  $("policies").replaceChildren(
    ...POLICIES.map(([key, name, hint]) => {
      const card = document.createElement("article");
      card.className = "card";
      card.dataset.policy = key;
      card.innerHTML = `
        <div class="name"></div>
        <div class="hint"></div>
        <span class="badge"></span>
        <div class="quote"></div>
        <div class="row"><span>Why</span><span class="why"></span></div>
        <div class="row"><span>Feeds used</span><span class="contrib"><i class="f0">a</i><i class="f1">b</i><i class="f2">c</i></span></div>
        <div class="row"><span>Expires in</span><span class="ttl"></span></div>
        <div class="expiry"><b></b></div>
        <div class="row"><span>Agreement</span><span class="thr"></span></div>
        <div class="row fwd-row"><span class="fwd-label">Forward</span><span class="fwd"></span></div>
        <div class="verdict"></div>`;
      card.querySelector(".name").textContent = name;
      card.querySelector(".hint").textContent = hint;
      return card;
    })
  );
  $("score").replaceChildren(
    ...POLICIES.map(([key, name]) => {
      const tr = document.createElement("tr");
      tr.dataset.policy = key;
      tr.innerHTML = "<td></td><td class='pub'></td><td class='bad'></td>";
      tr.firstChild.textContent = name;
      return tr;
    })
  );
  $("legend").replaceChildren(
    ...[
      ["feed-a", "var(--feed-a)", ""],
      ["feed-b", "var(--feed-b)", ""],
      ["feed-c", "var(--feed-c)", ""],
      ["true price", "var(--truth)", "dash"],
      ["strict quorum published", "var(--published)", "thick"],
    ].map(([label, color, cls]) => {
      const li = document.createElement("li");
      const s = document.createElement("s");
      s.className = cls;
      s.style.borderTopColor = color;
      li.append(s, label);
      return li;
    })
  );
}

function updateCards(i) {
  const pair = state.pair;
  const doc = state.doc;
  const now = pair.t_ms[i];
  const truth = pair.truth_tenth_ticks[i] / 10;
  for (const card of $("policies").children) {
    const c = pair.policies[card.dataset.policy];
    const status = c.status[i];
    const badge = card.querySelector(".badge");
    badge.className = `badge s${status}`;
    badge.textContent = doc.statuses[status];
    const quote = card.querySelector(".quote");
    const live = c.quality[i] > 0;
    if (live) {
      quote.className = "quote";
      quote.textContent = `${fmt(pair, c.bid[i])} / ${fmt(pair, c.ask[i])}`;
    } else {
      quote.className = "quote off";
      quote.textContent = "no price published";
    }
    card.querySelector(".why").textContent = reasonText(doc, c.reason[i]);
    card.querySelectorAll(".contrib i").forEach((el, k) => el.classList.toggle("on", ((c.contributors[i] >> k) & 1) === 1));
    const ttl = live ? Math.max(0, c.valid_until_100us[i] / 10 - now) : 0;
    card.querySelector(".ttl").textContent = live ? `${ttl.toFixed(0)} ms` : "–";
    card.querySelector(".expiry b").style.width = `${live ? Math.min(100, ttl / 5) : 0}%`;
    const thr = c.threshold_centi_bps[i];
    card.querySelector(".thr").textContent = thr > 0 ? `${(thr / 100).toFixed(2)} bps` : "not used";
    card.querySelector(".fwd-label").textContent = `${pair.forward_days}d forward`;
    card.querySelector(".fwd").textContent = c.forward_mid[i] > 0
      ? `${fmt(pair, c.forward_mid[i])} (${(c.forward_points_milli_pips[i] / 1000).toFixed(1)} pips)`
      : "withheld";
    const verdict = card.querySelector(".verdict");
    if (!live) {
      verdict.className = "verdict off";
      verdict.textContent = "Withheld";
    } else {
      const mid = (c.bid[i] + c.ask[i]) / 2;
      const err = bps(mid, truth);
      verdict.className = `verdict ${c.quality[i] === 2 ? "bad" : "ok"}`;
      verdict.textContent = `${c.quality[i] === 2 ? "Bad price" : "Within tolerance"}: ${err >= 0 ? "+" : ""}${err.toFixed(1)} bps vs true`;
    }
  }
}

function updateFeeds(i) {
  const pair = state.pair;
  const doc = state.doc;
  const truth = pair.truth_tenth_ticks[i] / 10;
  const s = pair.policies.strict_quorum_v1;
  $("feeds").replaceChildren(
    ...doc.sources.map((name, k) => {
      const tr = document.createElement("tr");
      const mid2 = pair.feed_twice_mid[k][i];
      const age = pair.feed_age_ms[k][i];
      const inQuorum = ((s.contributors[i] >> k) & 1) === 1;
      const reason = doc.reasons[s.source_reason[k][i]];
      const cells = [
        name,
        mid2 > 0 ? (mid2 / 2 / scale(pair)).toFixed(pair.decimals + 1) : "–",
        mid2 > 0 ? `${bps(mid2 / 2, truth) >= 0 ? "+" : ""}${bps(mid2 / 2, truth).toFixed(1)} bps` : "–",
        age >= 0 ? `${age} ms` : "–",
        inQuorum ? "in quorum" : reason === "NONE" ? "not used" : REASON_TEXT[reason] || reason.toLowerCase(),
      ];
      cells.forEach((text, j) => {
        const td = document.createElement("td");
        if (j === 0) {
          const dot = document.createElement("span");
          dot.className = "dot";
          dot.style.background = `var(${FEED_VARS[k]})`;
          td.append(dot);
        }
        if (j === 4) td.className = `reason ${inQuorum ? "in" : "out"}`;
        td.append(text);
        tr.append(td);
      });
      return tr;
    })
  );
  for (const tr of $("score").children) {
    const pre = pair.prefix[tr.dataset.policy];
    const n = i + 1;
    tr.querySelector(".pub").textContent = `${((100 * pre.pub[n]) / n).toFixed(1)}%`;
    const bad = pre.bad[n];
    tr.querySelector(".bad").textContent = `${bad} (${pre.pub[n] ? ((100 * bad) / pre.pub[n]).toFixed(1) : "0.0"}%)`;
  }
  $("score-note").textContent = `Counted over ${i + 1} sample${i ? "s" : ""} so far, one every ${state.doc.sample_ms} ms. Bad share is of prices published.`;
}

function updateLog(i) {
  let current = null;
  for (const li of $("log").children) {
    const future = Number(li.dataset.i) > i;
    li.classList.toggle("future", future);
    if (!future) current = li;
  }
  if (current && state.playing) {
    const log = $("log");
    const top = current.offsetTop - log.offsetTop;
    if (top < log.scrollTop || top > log.scrollTop + log.clientHeight - 30) log.scrollTop = top - log.clientHeight / 2;
  }
}

function updateFaults() {
  const active = faultsForPair().filter((f) => state.time >= f.start_ms && state.time < f.end_ms);
  const chips = active.length
    ? active.map((f) => {
        const el = document.createElement("span");
        el.className = f.kind === "volatility_regime" ? "chip regime" : "chip";
        el.textContent = faultLabel(f);
        return el;
      })
    : [Object.assign(document.createElement("span"), { className: "chip none", textContent: state.doc.faults.length ? "no fault injected right now" : "no faults in this scenario" })];
  $("active-faults").replaceChildren(...chips);
}

function drawChart() {
  const canvas = $("chart");
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth;
  const h = canvas.clientHeight;
  if (canvas.width !== w * dpr || canvas.height !== h * dpr) {
    canvas.width = w * dpr;
    canvas.height = h * dpr;
  }
  const ctx = canvas.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);
  const pair = state.pair;
  const t = pair.t_ms;
  const start = Math.max(t[0], state.time - WINDOW_MS);
  const end = start + WINDOW_MS;
  const i1 = findIndex(t, state.time);
  const i0 = findIndex(t, start);
  const sq = pair.policies.strict_quorum_v1;
  let lo = Infinity;
  let hi = -Infinity;
  const k = scale(pair);
  for (let i = i0; i <= i1; i++) {
    const tr = pair.truth_tenth_ticks[i] / 10;
    lo = Math.min(lo, tr);
    hi = Math.max(hi, tr);
    for (let f = 0; f < 3; f++) {
      const m = pair.feed_twice_mid[f][i] / 2;
      if (m > 0 && Math.abs(bps(m, tr)) < 60) {
        lo = Math.min(lo, m);
        hi = Math.max(hi, m);
      }
    }
  }
  const pad = Math.max((hi - lo) * 0.12, lo * 0.00004);
  lo -= pad;
  hi += pad;
  const left = 8;
  const right = 78;
  const top = 8;
  const bottom = 24;
  const pw = w - left - right;
  const ph = h - top - bottom;
  const x = (tm) => left + ((tm - start) / WINDOW_MS) * pw;
  const y = (v) => top + (1 - (v - lo) / (hi - lo)) * ph;
  state.geom = { x, start, left, pw, i0, i1 };

  for (const f of faultsForPair()) {
    const a = Math.max(f.start_ms, start);
    const b = Math.min(f.end_ms, state.time);
    if (b <= a) continue;
    ctx.fillStyle = f.kind === "volatility_regime" ? css("--regime") : css("--band");
    ctx.fillRect(x(a), top, x(b) - x(a), ph);
  }

  ctx.font = "11px ui-monospace, Menlo, monospace";
  ctx.fillStyle = css("--muted");
  ctx.strokeStyle = css("--grid");
  ctx.lineWidth = 1;
  ctx.textBaseline = "middle";
  for (let g = 0; g <= 4; g++) {
    const v = lo + ((hi - lo) * g) / 4;
    const yy = Math.round(y(v)) + 0.5;
    ctx.beginPath();
    ctx.moveTo(left, yy);
    ctx.lineTo(left + pw, yy);
    ctx.stroke();
    ctx.fillText((v / k).toFixed(pair.decimals + 1), left + pw + 8, yy);
  }
  ctx.textBaseline = "top";
  for (let s = Math.ceil(start / 1000) * 1000; s <= end; s += 1000) {
    ctx.fillText(`${(s / 1000).toFixed(0)} s`, x(s) - 8, top + ph + 6);
  }

  ctx.save();
  ctx.beginPath();
  ctx.rect(left, top, pw, ph);
  ctx.clip();
  const line = (getter, color, width, dash) => {
    ctx.strokeStyle = color;
    ctx.lineWidth = width;
    ctx.setLineDash(dash || []);
    ctx.lineJoin = "round";
    ctx.beginPath();
    let pen = false;
    for (let i = i0; i <= i1; i++) {
      const v = getter(i);
      if (v === null) {
        pen = false;
        continue;
      }
      if (pen) ctx.lineTo(x(t[i]), y(v));
      else ctx.moveTo(x(t[i]), y(v));
      pen = true;
    }
    ctx.stroke();
    ctx.setLineDash([]);
  };
  for (let f = 0; f < 3; f++) {
    line((i) => (pair.feed_twice_mid[f][i] > 0 ? pair.feed_twice_mid[f][i] / 2 : null), css(FEED_VARS[f]), 1.5);
  }
  line((i) => pair.truth_tenth_ticks[i] / 10, css("--truth"), 1.5, [5, 4]);
  line((i) => (sq.quality[i] > 0 ? (sq.bid[i] + sq.ask[i]) / 2 : null), css("--published"), 3);
  ctx.fillStyle = css("--bad");
  for (let i = i0; i <= i1; i++) {
    if (sq.quality[i] === 2) {
      ctx.beginPath();
      ctx.arc(x(t[i]), y((sq.bid[i] + sq.ask[i]) / 2), 4, 0, Math.PI * 2);
      ctx.fill();
    }
  }
  ctx.restore();

  if (state.hover !== null) {
    const hx = x(t[state.hover]);
    ctx.strokeStyle = css("--muted");
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(Math.round(hx) + 0.5, top);
    ctx.lineTo(Math.round(hx) + 0.5, top + ph);
    ctx.stroke();
  }
}

function showTip(ev) {
  const g = state.geom;
  if (!g) return;
  const rect = $("chart").getBoundingClientRect();
  const px = ev.clientX - rect.left;
  const tm = g.start + ((px - g.left) / g.pw) * WINDOW_MS;
  const pair = state.pair;
  const i = findIndex(pair.t_ms, tm);
  if (px < g.left || px > g.left + g.pw || i < g.i0 || i > g.i1) {
    hideTip();
    return;
  }
  state.hover = i;
  const doc = state.doc;
  const truth = pair.truth_tenth_ticks[i] / 10;
  const sq = pair.policies.strict_quorum_v1;
  const rows = [["true price", (truth / scale(pair)).toFixed(pair.decimals + 1)]];
  doc.sources.forEach((name, f) => {
    const m = pair.feed_twice_mid[f][i] / 2;
    rows.push([name, m > 0 ? `${(m / scale(pair)).toFixed(pair.decimals + 1)} (${bps(m, truth).toFixed(1)})` : "–"]);
  });
  rows.push(["published", sq.quality[i] > 0 ? fmt(pair, (sq.bid[i] + sq.ask[i]) / 2) : "withheld"]);
  rows.push(["status", doc.statuses[sq.status[i]]]);
  const tip = $("tip");
  tip.replaceChildren();
  const head = document.createElement("div");
  head.className = "t";
  head.textContent = `${(pair.t_ms[i] / 1000).toFixed(2)} s · feed errors in bps`;
  tip.append(head);
  for (const [a, b] of rows) {
    const d = document.createElement("div");
    const s1 = document.createElement("span");
    const s2 = document.createElement("span");
    s1.textContent = a;
    s2.textContent = b;
    d.append(s1, s2);
    tip.append(d);
  }
  tip.hidden = false;
  const wrap = rect.width;
  const tx = px + 16 + 200 > wrap ? px - 16 - tip.offsetWidth : px + 16;
  tip.style.left = `${tx}px`;
  tip.style.top = "12px";
  drawChart();
}

function hideTip() {
  state.hover = null;
  $("tip").hidden = true;
  drawChart();
}

function update(force) {
  const pair = state.pair;
  const i = findIndex(pair.t_ms, state.time);
  $("time").value = state.time;
  $("clock").textContent = `${(state.time / 1000).toFixed(2)} s / ${(pair.t_ms[pair.t_ms.length - 1] / 1000).toFixed(0)} s`;
  if (force || i !== state.i) {
    state.i = i;
    updateCards(i);
    updateFeeds(i);
    updateLog(i);
    updateFaults();
  }
  if (state.hover !== null && (state.hover < state.geom?.i0 || state.playing)) {
    state.hover = null;
    $("tip").hidden = true;
  }
  drawChart();
}

function frame(ts) {
  if (!state.playing) return;
  const dt = state.last ? ts - state.last : 0;
  state.last = ts;
  const t = state.pair.t_ms;
  state.time = Math.min(t[t.length - 1], state.time + dt * state.speed);
  update(false);
  if (state.time >= t[t.length - 1]) {
    setPlaying(false);
    return;
  }
  requestAnimationFrame(frame);
}

function setPlaying(on) {
  state.playing = on;
  const btn = $("play");
  btn.textContent = on ? "Pause" : "Play";
  btn.setAttribute("aria-label", on ? "Pause" : "Play");
  if (on) {
    const t = state.pair.t_ms;
    if (state.time >= t[t.length - 1]) state.time = t[0];
    state.last = 0;
    requestAnimationFrame(frame);
  }
}

async function main() {
  buildCards();
  state.index = await loadJson("data/index.json");
  const sel = $("scenario");
  sel.replaceChildren(
    ...state.index.scenarios.map((s) => new Option(`${s.scenario} (${(s.duration_ms / 1000).toFixed(0)} s)`, s.scenario))
  );
  const wanted = new URLSearchParams(location.search).get("scenario");
  const first = state.index.scenarios.some((s) => s.scenario === wanted) ? wanted : state.index.scenarios[0].scenario;
  sel.value = first;
  await loadScenario(first);
  sel.addEventListener("change", async () => {
    setPlaying(false);
    history.replaceState(null, "", `?scenario=${encodeURIComponent(sel.value)}`);
    await loadScenario(sel.value);
  });
  $("pair").addEventListener("change", (e) => selectPair(Number(e.target.value)));
  $("play").addEventListener("click", () => setPlaying(!state.playing));
  $("speed").addEventListener("change", (e) => (state.speed = Number(e.target.value)));
  $("time").addEventListener("input", (e) => {
    state.time = Number(e.target.value);
    update(false);
  });
  const canvas = $("chart");
  canvas.addEventListener("mousemove", showTip);
  canvas.addEventListener("mouseleave", hideTip);
  window.addEventListener("resize", () => drawChart());
  matchMedia("(prefers-color-scheme: dark)").addEventListener("change", () => drawChart());
  document.addEventListener("keydown", (e) => {
    if (e.code === "Space" && !["SELECT", "INPUT", "BUTTON"].includes(document.activeElement.tagName)) {
      e.preventDefault();
      setPlaying(!state.playing);
    }
  });
}

main().catch((err) => {
  document.body.insertAdjacentHTML("afterbegin", `<p class="notice">Could not load replay data: ${String(err.message).replace(/[<>&]/g, "")}</p>`);
});
