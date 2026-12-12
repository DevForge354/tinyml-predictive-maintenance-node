/*
 * qnx.js: "QNX Edge Gateway" panel. Shows what the QNX 8.0 gateway (qnx/) publishes
 * on pdm/<id>/qnx/{status,result,event,metrics}:
 *
 *   1. ESP32 vs QNX: the node's debounced state next to the gateway's, computed
 *      independently on QNX from the raw windows, plus a strip of the last 120
 *      per-window classes (NN on top, decision tree below).
 *   2. Reliability: windows processed, windows lost (gaps in window_id), duplicates,
 *      worker restarts by the supervisor and how fast the last one recovered.
 *   3. Real-time: per-window wake-up latency (window received -> picked up by the
 *      SCHED_FIFO dsp thread) and receive -> result time, plus the 10 s timings.
 *
 * API used by app.js: PdmQnx.message(kind, data, time), .nodeState(key), .reset(),
 * .setTheme(). All text is set with textContent.
 */
(function () {
  "use strict";

  const STRIP_LEN = 120;     // windows in the class strip (~30 s)
  const CHART_LEN = 240;     // windows in the latency chart (~1 min)
  const OFFLINE_AFTER_MS = 45000;
  const CLASS_KEYS = ["normal", "imbalance", "loose", "idle"];
  const LABEL = { normal: "Normal", imbalance: "Imbalance", loose: "Loose", idle: "Idle", waiting: "Waiting",
                  offline: "Offline", sensor: "Sensor down" };

  const $ = (id) => document.getElementById(id);
  const el = {
    verdict: $("qnx-verdict"),
    verdictText: $("qnx-verdict-text"),
    nodeState: $("qnx-node-state"),
    gwState: $("qnx-gw-state"),
    match: $("qnx-match"),
    strip: $("qnx-strip"),
    agree: $("qnx-agree"),
    windows: $("qnx-windows"),
    lost: $("qnx-lost"),
    lostSub: $("qnx-lost-sub"),
    restarts: $("qnx-restarts"),
    restartsSub: $("qnx-restarts-sub"),
    recovery: $("qnx-recovery"),
    recoverySub: $("qnx-recovery-sub"),
    prio: $("qnx-prio"),
    health: $("qnx-health"),
    feat: $("qnx-feat"),
    nn: $("qnx-nn"),
    wake: $("qnx-wake"),
    chart: $("qnx-lat-chart"),
    empty: $("qnx-empty"),
  };
  if (!el.verdict) return;   // panel not in this page

  let nodeKey = "waiting";
  let gwState = "waiting";
  let gwStatusAt = 0;
  let lastMetrics = null;
  let strip = [];            // {nn, tree}
  let agreeN = 0, agreeTotal = 0;
  let latChart = null;
  let chartDirty = false;

  function cssVar(name, fallback) {
    const v = getComputedStyle(document.documentElement).getPropertyValue(name).trim();
    return v || fallback;
  }
  function colors() {
    return {
      normal: cssVar("--c-normal", "#22c55e"),
      imbalance: cssVar("--c-imbalance", "#f59e0b"),
      loose: cssVar("--c-loose", "#ef4444"),
      idle: cssVar("--c-idle", "#94a3b8"),
      tick: cssVar("--chart-tick", "#8ea0ba"),
      grid: cssVar("--chart-grid", "rgba(148,163,184,0.15)"),
      line: cssVar("--chart-line", "#38bdf8"),
    };
  }

  function fmtUs(v) {
    if (typeof v !== "number") return "—";
    return v >= 1000 ? `${(v / 1000).toFixed(1)} ms` : `${v} µs`;
  }

  /* ---------------- state comparison ---------------- */
  function setChip(node, key) {
    node.textContent = LABEL[key] || key;
    node.dataset.state = key;
  }

  function renderStates() {
    setChip(el.nodeState, nodeKey);
    const gwShown = gwOnline() ? gwState : "offline";
    setChip(el.gwState, gwShown);
    const comparable = CLASS_KEYS.includes(nodeKey) && CLASS_KEYS.includes(gwShown);
    el.match.dataset.match = comparable ? (nodeKey === gwShown ? "yes" : "no") : "na";
    el.match.textContent = comparable ? (nodeKey === gwShown ? "agree" : "differ") : "—";
  }

  function gwOnline() {
    return gwState !== "offline" && gwStatusAt > 0 && Date.now() - gwStatusAt < OFFLINE_AFTER_MS;
  }

  /* ---------------- class strip ---------------- */
  function drawStrip() {
    const c = el.strip;
    const dpr = window.devicePixelRatio || 1;
    const w = c.clientWidth, h = c.clientHeight;
    if (!w || !h) return;
    c.width = Math.round(w * dpr);
    c.height = Math.round(h * dpr);
    const g = c.getContext("2d");
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    g.clearRect(0, 0, w, h);
    const col = colors();
    const cw = w / STRIP_LEN, rh = (h - 4) / 2;
    strip.forEach((s, i) => {
      const x = (STRIP_LEN - strip.length + i) * cw;
      g.fillStyle = col[s.nn] || col.idle;
      g.fillRect(x, 0, Math.max(1, cw - 0.5), rh);
      g.fillStyle = col[s.tree] || col.idle;
      g.fillRect(x, rh + 4, Math.max(1, cw - 0.5), rh);
    });
  }

  /* ---------------- latency chart ---------------- */
  function ensureChart() {
    if (latChart || typeof Chart === "undefined" || !el.chart) return;
    const col = colors();
    latChart = new Chart(el.chart, {
      type: "line",
      data: {
        labels: [],
        datasets: [
          { label: "wake-up (µs)", data: [], borderColor: col.line, backgroundColor: "transparent",
            borderWidth: 1.5, pointRadius: 0, tension: 0 },
          { label: "receive → result (µs)", data: [], borderColor: col.imbalance, backgroundColor: "transparent",
            borderWidth: 1.5, pointRadius: 0, tension: 0 },
        ],
      },
      options: {
        animation: false,
        maintainAspectRatio: false,
        plugins: { legend: { labels: { color: col.tick, boxWidth: 10, font: { size: 10 } } } },
        scales: {
          x: { display: false },
          y: { beginAtZero: true, ticks: { color: col.tick, font: { size: 10 } }, grid: { color: col.grid } },
        },
      },
    });
  }

  function pushLatency(windowId, wake, proc) {
    ensureChart();
    if (!latChart) return;
    const d = latChart.data;
    d.labels.push(windowId);
    d.datasets[0].data.push(wake);
    d.datasets[1].data.push(proc);
    if (d.labels.length > CHART_LEN) {
      d.labels.shift();
      d.datasets[0].data.shift();
      d.datasets[1].data.shift();
    }
    chartDirty = true;
  }

  /* ---------------- messages ---------------- */
  function onResult(r) {
    const nn = String(r.class || "idle");
    const tree = String(r.tree || "idle");
    strip.push({ nn, tree });
    if (strip.length > STRIP_LEN) strip.shift();
    if (nn !== "idle") {
      agreeTotal++;
      if (nn === tree) agreeN++;
    }
    el.agree.textContent = agreeTotal
      ? `NN and tree agree on ${Math.round((100 * agreeN) / agreeTotal)} % of ${agreeTotal} running windows`
      : "NN (top) and decision tree (bottom), one cell per window";
    if (typeof r.wake_us === "number" && typeof r.proc_us === "number") {
      pushLatency(r.window_id, r.wake_us, r.proc_us);
    }
    if (typeof r.health === "number") el.health.textContent = `${r.health.toFixed(1)} %`;
    if (typeof r.state === "string" && gwState !== r.state) {
      gwState = r.state;
      gwStatusAt = Date.now();
      renderStates();
    }
    el.empty.hidden = true;
  }

  function onStatus(s) {
    gwState = String(s.state || "waiting");
    gwStatusAt = gwState === "offline" ? 0 : Date.now();
    if (typeof s.health === "number" && gwState !== "offline") el.health.textContent = `${s.health.toFixed(1)} %`;
    renderStates();
    renderVerdict();
  }

  function onMetrics(m) {
    lastMetrics = m;
    gwStatusAt = Date.now();
    el.windows.textContent = m.windows ?? "—";
    const lost = (m.gaps ?? 0) + (m.dropped ?? 0);
    el.lost.textContent = lost;
    el.lost.dataset.bad = lost > 0 ? "1" : "0";
    el.lostSub.textContent = `gaps ${m.gaps ?? 0} · queue drops ${m.dropped ?? 0} · dup ${m.dup ?? 0}`;
    if (m.supervised) {
      el.restarts.textContent = m.restarts ?? 0;
      el.restartsSub.textContent = m.restarts ? String(m.last_failure || "") : "supervisor watching";
      if (m.restarts) {
        el.recovery.textContent = `${Number(m.recovery_ms).toFixed(1)} ms`;
        el.recoverySub.textContent = m.online_ms ? `back on MQTT in ${(m.online_ms / 1000).toFixed(1)} s` : "reconnecting…";
      } else {
        el.recovery.textContent = "—";
        el.recoverySub.textContent = "no failure yet";
      }
    } else {
      el.restarts.textContent = "—";
      el.restartsSub.textContent = "not supervised";
    }
    el.prio.textContent = m.dsp_prio ? `FIFO ${m.dsp_prio}` : "default";
    el.feat.textContent = m.feat_us ? `${fmtUs(m.feat_us.avg)} / ${fmtUs(m.feat_us.max)}` : "—";
    el.nn.textContent = m.nn_us && m.nn_us.n ? `${fmtUs(m.nn_us.avg)} / ${fmtUs(m.nn_us.max)}` : "—";
    el.wake.textContent = m.wake_us ? `${fmtUs(m.wake_us.avg)} / ${fmtUs(m.wake_us.max)}` : "—";
    el.empty.hidden = true;
    renderStates();
    renderVerdict();
  }

  function renderVerdict() {
    let level = "wait";
    let text = "Waiting for the QNX gateway (pdm/<id>/qnx/...). Start pdm_supervisor in QNX.";
    if (gwState === "offline") {
      level = "bad";
      text = "QNX gateway not running (its last status was offline). Start pdm_supervisor in QNX to bring it online.";
    } else if (gwStatusAt && !gwOnline()) {
      level = "bad";
      text = "No message from the QNX gateway for 45 s.";
    } else if (lastMetrics || gwStatusAt) {
      const m = lastMetrics || {};
      const lost = (m.gaps ?? 0) + (m.dropped ?? 0);
      const parts = ["QNX 8.0 gateway online"];
      if (m.dsp_prio) parts.push(`dsp thread SCHED_FIFO ${m.dsp_prio}`);
      if (m.supervised) parts.push(`${m.restarts || 0} restart${m.restarts === 1 ? "" : "s"}`);
      parts.push(`${lost} window${lost === 1 ? "" : "s"} lost`);
      level = lost > 0 || (m.wake_us && m.wake_us.max > 1000) ? "warn" : "ok";
      text = parts.join(" · ");
    }
    el.verdict.dataset.level = level;
    el.verdictText.textContent = text;
  }

  /* ---------------- API ---------------- */
  function message(kind, data, time) {
    if (kind === "result") onResult(data);
    else if (kind === "status") onStatus(data);
    else if (kind === "metrics") onMetrics(data);
    // qnx/event: the debounced events also show in the gateway state; not duplicated here
  }

  function nodeState(key) {
    nodeKey = key;
    renderStates();
  }

  function reset() {
    gwState = "waiting";
    gwStatusAt = 0;
    lastMetrics = null;
    strip = [];
    agreeN = agreeTotal = 0;
    if (latChart) {
      latChart.data.labels.length = 0;
      latChart.data.datasets.forEach((d) => { d.data.length = 0; });
      latChart.update("none");
    }
    for (const k of ["windows", "lost", "restarts", "recovery", "prio", "health", "feat", "nn", "wake"]) {
      el[k].textContent = "—";
    }
    el.lostSub.textContent = "gaps · queue drops · dup";
    el.restartsSub.textContent = "by the supervisor";
    el.recoverySub.textContent = "failure → worker ready";
    el.agree.textContent = "NN (top) and decision tree (bottom), one cell per window";
    el.empty.hidden = false;
    renderStates();
    renderVerdict();
    drawStrip();
  }

  function setTheme() {
    if (latChart) {
      const col = colors();
      latChart.data.datasets[0].borderColor = col.line;
      latChart.data.datasets[1].borderColor = col.imbalance;
      latChart.options.scales.y.ticks.color = col.tick;
      latChart.options.scales.y.grid.color = col.grid;
      latChart.options.plugins.legend.labels.color = col.tick;
      latChart.update("none");
    }
    drawStrip();
  }

  // Redraw at most once a second (results arrive ~4 per second), and notice silence.
  setInterval(() => {
    if (chartDirty && latChart) {
      latChart.update("none");
      chartDirty = false;
    }
    drawStrip();
    if (gwStatusAt && !gwOnline()) {
      renderStates();
      renderVerdict();
    }
  }, 1000);
  window.addEventListener("resize", drawStrip);

  window.PdmQnx = { message, nodeState, reset, setTheme };
  reset();
})();
