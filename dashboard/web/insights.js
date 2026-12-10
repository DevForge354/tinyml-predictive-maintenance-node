/*
 * insights.js: three extra dashboard panels built only from data the node already
 * publishes (pdm/<id>/status, /event, /metrics). No firmware change needed.
 *
 *   1. State timeline + summary: coloured strip of machine states over time, % time per
 *      state, availability, fault count, time since the last fault.
 *   2. Fault statistics: doughnut of fault classes, per-class count / mean and min
 *      confidence / last seen, mean time between faults, mean time to clear.
 *   3. Sensor & link health: per-minute read errors and overruns (from the cumulative
 *      counters in metrics), Wi-Fi RSSI and free heap history, plus a plain-language
 *      verdict ("motor noise suspected", "weak Wi-Fi", ...).
 *
 * API used by app.js: PdmInsights.reset(), .state(key, time), .event(ev, time),
 * .metrics(m, time), .setTheme(). Times are the message timestamps, so replays at 5x
 * still produce correct durations. All text is set with textContent.
 */
(function () {
  "use strict";

  const TRACKED = ["normal", "imbalance", "loose", "idle", "offline", "sensor"];
  const LABEL = {
    normal: "Normal", imbalance: "Imbalance", loose: "Loose",
    idle: "Idle", offline: "Offline", sensor: "Sensor down",
  };
  const FAULT_CLASSES = ["imbalance", "loose"];
  const MAX_SEGMENTS = 2000;
  const MAX_METRIC_POINTS = 120;   // 2 h at one metrics message per minute

  const $ = (id) => document.getElementById(id);
  const el = {
    strip: $("ins-strip"),
    stripStart: $("ins-strip-start"),
    stripEnd: $("ins-strip-end"),
    shares: $("ins-shares"),
    avail: $("ins-avail"),
    faultCount: $("ins-fault-count"),
    sinceFault: $("ins-since-fault"),
    observed: $("ins-observed"),
    donut: $("ins-donut"),
    donutTotal: $("ins-donut-total"),
    faultTable: $("ins-fault-table"),
    mtbf: $("ins-mtbf"),
    mttc: $("ins-mttc"),
    perHour: $("ins-per-hour"),
    errChart: $("ins-err-chart"),
    linkChart: $("ins-link-chart"),
    verdict: $("ins-verdict"),
    verdictText: $("ins-verdict-text"),
    healthEmpty: $("ins-health-empty"),
  };
  if (!el.strip) return;   // panels not on this page

  /* ------------------------------------------------------------ state */
  let segments = [];          // { state, start: ms, end: ms }
  let paused = true;          // true while not connected (no tracked state yet)
  let faults = [];            // { cls, conf, t: ms }
  let openFault = null;       // ms when the current fault started (for time-to-clear)
  let clearDurations = [];    // ms
  let prevMetric = null;      // { uptime, read_err, overruns, t }
  const errLabels = [], errRead = [], errOver = [];
  const linkLabels = [], linkRssi = [], linkHeap = [];
  let donutChart = null, errChart = null, linkChart = null;

  function cssVar(name, fallback) {
    const v = getComputedStyle(document.documentElement).getPropertyValue(name).trim();
    return v || fallback;
  }
  function stateColor(s) {
    return {
      normal: cssVar("--c-normal", "#22c55e"),
      imbalance: cssVar("--c-imbalance", "#f59e0b"),
      loose: cssVar("--c-loose", "#ef4444"),
      idle: cssVar("--c-idle", "#94a3b8"),
      offline: cssVar("--c-offline", "#475569"),
      sensor: cssVar("--c-sensor", "#a855f7"),
    }[s] || "#64748b";
  }
  function isReplay() {
    const b = document.getElementById("replay-banner");
    return !!b && !b.classList.contains("hidden");
  }
  function fmtDur(ms) {
    if (!(ms >= 0)) return "—";
    const s = Math.round(ms / 1000);
    if (s < 60) return `${s}s`;
    const m = Math.floor(s / 60);
    if (m < 60) return `${m}m ${s % 60}s`;
    return `${Math.floor(m / 60)}h ${m % 60}m`;
  }
  function fmtClock(ms) {
    return new Date(ms).toLocaleTimeString([], { hour12: false, hour: "2-digit", minute: "2-digit", second: "2-digit" });
  }
  function shortTime(d) {
    return d.toLocaleTimeString([], { hour12: false, hour: "2-digit", minute: "2-digit" });
  }

  /* ------------------------------------------------------------ charts */
  function axisColors() {
    return { tick: cssVar("--chart-tick", "#8ea0ba"), grid: cssVar("--chart-grid", "rgba(148,163,184,0.15)") };
  }

  function initCharts() {
    if (typeof Chart === "undefined") return;
    const ax = axisColors();
    const smallFont = { size: 10 };

    donutChart = new Chart(el.donut.getContext("2d"), {
      type: "doughnut",
      data: {
        labels: ["Imbalance", "Loose"],
        datasets: [{
          data: [0, 0],
          backgroundColor: [stateColor("imbalance"), stateColor("loose")],
          borderColor: cssVar("--bg-page", "#0b1220"),
          borderWidth: 2,
          hoverOffset: 6,
        }],
      },
      options: {
        responsive: true,
        maintainAspectRatio: false,
        cutout: "68%",
        animation: { duration: 400 },
        plugins: { legend: { display: false } },
      },
    });

    errChart = new Chart(el.errChart.getContext("2d"), {
      type: "bar",
      data: {
        labels: errLabels,
        datasets: [
          { label: "I2C read errors / min", data: errRead, backgroundColor: stateColor("loose"), borderRadius: 3 },
          { label: "Overruns / min", data: errOver, backgroundColor: stateColor("imbalance"), borderRadius: 3 },
        ],
      },
      options: {
        responsive: true,
        maintainAspectRatio: false,
        animation: { duration: 200 },
        plugins: { legend: { labels: { color: ax.tick, boxWidth: 10, font: smallFont } } },
        scales: {
          x: { ticks: { color: ax.tick, maxTicksLimit: 6, maxRotation: 0, font: smallFont }, grid: { display: false } },
          y: { beginAtZero: true, ticks: { color: ax.tick, font: smallFont, precision: 0 }, grid: { color: ax.grid } },
        },
      },
    });

    linkChart = new Chart(el.linkChart.getContext("2d"), {
      type: "line",
      data: {
        labels: linkLabels,
        datasets: [
          { label: "Wi-Fi RSSI (dBm)", data: linkRssi, borderColor: cssVar("--accent", "#38bdf8"),
            backgroundColor: "transparent", yAxisID: "y", tension: 0.3, pointRadius: 2, borderWidth: 2 },
          { label: "Free heap (KB)", data: linkHeap, borderColor: stateColor("normal"),
            backgroundColor: "transparent", yAxisID: "y1", tension: 0.3, pointRadius: 2, borderWidth: 2,
            borderDash: [5, 4] },
        ],
      },
      options: {
        responsive: true,
        maintainAspectRatio: false,
        animation: { duration: 200 },
        plugins: { legend: { labels: { color: ax.tick, boxWidth: 10, font: smallFont } } },
        scales: {
          x: { ticks: { color: ax.tick, maxTicksLimit: 6, maxRotation: 0, font: smallFont }, grid: { display: false } },
          y: { suggestedMin: -90, suggestedMax: -30, position: "left",
               ticks: { color: ax.tick, font: smallFont }, grid: { color: ax.grid } },
          y1: { position: "right", ticks: { color: ax.tick, font: smallFont }, grid: { display: false } },
        },
      },
    });
  }

  function applyTheme() {
    const ax = axisColors();
    if (donutChart) {
      const ds = donutChart.data.datasets[0];
      ds.backgroundColor = [stateColor("imbalance"), stateColor("loose")];
      ds.borderColor = cssVar("--bg-page", "#0b1220");
      donutChart.update("none");
    }
    [errChart, linkChart].forEach((c) => {
      if (!c) return;
      c.options.plugins.legend.labels.color = ax.tick;
      Object.values(c.options.scales).forEach((s) => {
        s.ticks.color = ax.tick;
        if (s.grid && s.grid.display !== false) s.grid.color = ax.grid;
      });
    });
    if (errChart) {
      errChart.data.datasets[0].backgroundColor = stateColor("loose");
      errChart.data.datasets[1].backgroundColor = stateColor("imbalance");
      errChart.update("none");
    }
    if (linkChart) {
      linkChart.data.datasets[0].borderColor = cssVar("--accent", "#38bdf8");
      linkChart.data.datasets[1].borderColor = stateColor("normal");
      linkChart.update("none");
    }
    renderTimeline();
  }

  /* ------------------------------------------------------------ 1. timeline */
  function onState(key, time) {
    if (!TRACKED.includes(key)) {   // "waiting": dashboard disconnected, stop the clock
      paused = true;
      return;
    }
    paused = false;
    let t = (time instanceof Date ? time : new Date()).getTime();
    const last = segments[segments.length - 1];
    if (last && t < last.end) t = last.end;   // node clock slightly behind ours: clamp
    if (last && last.state === key) {
      last.end = t;
    } else {
      if (last) last.end = t;
      segments.push({ state: key, start: t, end: t });
      if (segments.length > MAX_SEGMENTS) segments.shift();
    }
    renderTimeline();
  }

  function totals() {
    const out = Object.fromEntries(TRACKED.map((s) => [s, 0]));
    segments.forEach((g) => { out[g.state] += g.end - g.start; });
    return out;
  }

  function renderTimeline() {
    const cvs = el.strip;
    const dpr = window.devicePixelRatio || 1;
    const w = cvs.clientWidth, h = cvs.clientHeight;
    if (!w || !h) return;
    if (cvs.width !== Math.round(w * dpr) || cvs.height !== Math.round(h * dpr)) {
      cvs.width = Math.round(w * dpr);
      cvs.height = Math.round(h * dpr);
    }
    const ctx = cvs.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);

    if (!segments.length) {
      ctx.fillStyle = cssVar("--tile-bg", "rgba(148,163,184,0.1)");
      ctx.fillRect(0, 0, w, h);
      el.stripStart.textContent = "—";
      el.stripEnd.textContent = "—";
      renderSummary();
      return;
    }
    const t0 = segments[0].start;
    const t1 = Math.max(segments[segments.length - 1].end, t0 + 1000);
    const span = t1 - t0;
    segments.forEach((g) => {
      const x0 = ((g.start - t0) / span) * w;
      const x1 = ((g.end - t0) / span) * w;
      ctx.fillStyle = stateColor(g.state);
      ctx.fillRect(x0, 0, Math.max(1.5, x1 - x0), h);
    });
    // Fault markers
    ctx.fillStyle = cssVar("--text-primary", "#e2e8f0");
    faults.forEach((f) => {
      if (f.t < t0 || f.t > t1) return;
      const x = ((f.t - t0) / span) * w;
      ctx.beginPath();
      ctx.moveTo(x - 4, 0);
      ctx.lineTo(x + 4, 0);
      ctx.lineTo(x, 6);
      ctx.closePath();
      ctx.fill();
    });
    el.stripStart.textContent = fmtClock(t0);
    el.stripEnd.textContent = fmtClock(t1);
    renderSummary();
  }

  function renderSummary() {
    const tot = totals();
    const all = Object.values(tot).reduce((a, b) => a + b, 0);
    el.shares.replaceChildren();
    TRACKED.forEach((s) => {
      if (s === "sensor" && tot[s] === 0) return;
      const chip = document.createElement("div");
      chip.className = "ins-share";
      chip.style.setProperty("--k", stateColor(s));
      const dot = document.createElement("span");
      dot.className = "ins-dot";
      const name = document.createElement("span");
      name.className = "ins-share-name";
      name.textContent = LABEL[s];
      const pct = document.createElement("span");
      pct.className = "ins-share-pct";
      pct.textContent = all > 0 ? `${((tot[s] / all) * 100).toFixed(0)} %` : "—";
      const dur = document.createElement("span");
      dur.className = "ins-share-dur";
      dur.textContent = all > 0 ? fmtDur(tot[s]) : "";
      chip.append(dot, name, pct, dur);
      el.shares.append(chip);
    });

    const running = tot.normal + tot.imbalance + tot.loose;
    el.avail.textContent = running > 0 ? `${((tot.normal / running) * 100).toFixed(1)} %` : "—";
    el.faultCount.textContent = String(faults.length);
    if (faults.length) {
      const lastT = faults[faults.length - 1].t;
      const ref = isReplay() || !segments.length ? segments[segments.length - 1].end : Date.now();
      el.sinceFault.textContent = fmtDur(Math.max(0, ref - lastT));
    } else {
      el.sinceFault.textContent = "—";
    }
    el.observed.textContent = all > 0 ? fmtDur(all) : "—";
  }

  /* ------------------------------------------------------------ 2. fault stats */
  function onEvent(ev, time) {
    const t = (time instanceof Date ? time : new Date()).getTime();
    const cls = String(ev.class || "").toLowerCase();
    if (ev.event === "fault") {
      faults.push({ cls, conf: typeof ev.confidence === "number" ? ev.confidence : null, t });
      if (openFault === null) openFault = t;
    } else if (ev.event === "cleared" && openFault !== null) {
      clearDurations.push(t - openFault);
      openFault = null;
    }
    renderFaults();
    renderTimeline();
  }

  function renderFaults() {
    const counts = FAULT_CLASSES.map((c) => faults.filter((f) => f.cls === c).length);
    if (donutChart) {
      donutChart.data.datasets[0].data = counts;
      donutChart.update();
    }
    el.donutTotal.textContent = String(faults.length);

    el.faultTable.replaceChildren();
    FAULT_CLASSES.forEach((c) => {
      const list = faults.filter((f) => f.cls === c);
      const confs = list.map((f) => f.conf).filter((x) => typeof x === "number");
      const row = document.createElement("tr");
      row.style.setProperty("--k", stateColor(c));
      const cells = [
        LABEL[c],
        String(list.length),
        confs.length ? `${((confs.reduce((a, b) => a + b, 0) / confs.length) * 100).toFixed(1)} %` : "—",
        list.length ? fmtClock(list[list.length - 1].t) : "—",
      ];
      cells.forEach((txt, i) => {
        const td = document.createElement("td");
        if (i === 0) {
          const dot = document.createElement("span");
          dot.className = "ins-dot";
          td.append(dot);
        }
        td.append(document.createTextNode(txt));
        row.append(td);
      });
      el.faultTable.append(row);
    });

    if (faults.length >= 2) {
      const gaps = [];
      for (let i = 1; i < faults.length; i++) gaps.push(faults[i].t - faults[i - 1].t);
      el.mtbf.textContent = fmtDur(gaps.reduce((a, b) => a + b, 0) / gaps.length);
    } else {
      el.mtbf.textContent = "—";
    }
    el.mttc.textContent = clearDurations.length
      ? fmtDur(clearDurations.reduce((a, b) => a + b, 0) / clearDurations.length)
      : "—";
    const tot = totals();
    const running = tot.normal + tot.imbalance + tot.loose;
    el.perHour.textContent = running > 60000 ? (faults.length / (running / 3600000)).toFixed(1) : "—";
  }

  /* ------------------------------------------------------------ 3. sensor & link */
  function onMetrics(m, time) {
    if (typeof m.uptime_s !== "number") return;
    const t = time instanceof Date ? time : new Date();
    el.healthEmpty.classList.add("hidden");
    const label = shortTime(t);

    const cur = { uptime: m.uptime_s, read_err: m.read_err, overruns: m.overruns };
    if (prevMetric && cur.uptime > prevMetric.uptime) {
      const mins = (cur.uptime - prevMetric.uptime) / 60;
      const dRead = Math.max(0, (cur.read_err ?? 0) - (prevMetric.read_err ?? 0)) / mins;
      const dOver = Math.max(0, (cur.overruns ?? 0) - (prevMetric.overruns ?? 0)) / mins;
      pushCapped(errLabels, label);
      pushCapped(errRead, +dRead.toFixed(1));
      pushCapped(errOver, +dOver.toFixed(1));
      if (errChart) errChart.update();
      setVerdict(dRead, dOver, m);
    } else {
      setVerdict(null, null, m);
    }
    prevMetric = cur;   // a reboot (uptime went down) simply restarts the deltas

    pushCapped(linkLabels, label);
    pushCapped(linkRssi, typeof m.rssi === "number" && m.rssi !== 0 ? m.rssi : null);
    pushCapped(linkHeap, typeof m.free_heap === "number" ? +(m.free_heap / 1024).toFixed(1) : null);
    if (linkChart) linkChart.update();
  }

  function pushCapped(arr, v) {
    arr.push(v);
    if (arr.length > MAX_METRIC_POINTS) arr.shift();
  }

  function setVerdict(dRead, dOver, m) {
    const issues = [];
    let level = "ok";
    if (dRead !== null && dRead >= 5) {
      issues.push(`${dRead.toFixed(0)} I2C read errors/min: motor noise suspected (add a 0.1 µF capacitor across the motor, keep sensor wires away from motor leads)`);
      level = "bad";
    } else if (dRead !== null && dRead > 0) {
      issues.push(`${dRead.toFixed(1)} I2C read errors/min`);
      if (level === "ok") level = "warn";
    }
    if (dOver !== null && dOver >= 30) {
      issues.push(`${dOver.toFixed(0)} overruns/min (missed samples)`);
      level = "bad";
    } else if (dOver !== null && dOver >= 5) {
      issues.push(`${dOver.toFixed(0)} overruns/min`);
      if (level === "ok") level = "warn";
    }
    if (typeof m.rssi === "number" && m.rssi !== 0 && m.rssi < -78) {
      issues.push(`weak Wi-Fi (${m.rssi} dBm)`);
      if (level === "ok") level = "warn";
    }
    if (typeof m.dropped === "number" && m.dropped > 0) {
      issues.push(`${m.dropped} samples dropped since boot`);
      if (level === "ok") level = "warn";
    }
    el.verdict.setAttribute("data-level", dRead === null ? "wait" : level);
    if (dRead === null) {
      el.verdictText.textContent = "Collecting: rates appear after the second metrics message (about 1 min).";
    } else if (!issues.length) {
      el.verdictText.textContent = "All clear: no read errors or overruns in the last minute, Wi-Fi OK.";
    } else {
      el.verdictText.textContent = issues.join(" · ");
    }
  }

  /* ------------------------------------------------------------ reset / tick */
  function reset() {
    segments = [];
    paused = true;
    faults = [];
    openFault = null;
    clearDurations = [];
    prevMetric = null;
    [errLabels, errRead, errOver, linkLabels, linkRssi, linkHeap].forEach((a) => { a.length = 0; });
    if (errChart) errChart.update("none");
    if (linkChart) linkChart.update("none");
    el.healthEmpty.classList.remove("hidden");
    el.verdict.setAttribute("data-level", "wait");
    el.verdictText.textContent = "Waiting for metrics (published every 60 s).";
    renderFaults();
    renderTimeline();
  }

  // Live: keep the current segment growing between status messages (heartbeat is 30 s).
  setInterval(() => {
    if (isReplay() || paused || !segments.length) return;
    const last = segments[segments.length - 1];
    const now = Date.now();
    if (now > last.end) last.end = now;
    renderTimeline();
  }, 1000);

  window.addEventListener("resize", () => renderTimeline());

  initCharts();
  reset();

  window.PdmInsights = {
    reset,
    state: onState,
    event: onEvent,
    metrics: onMetrics,
    setTheme: applyTheme,
  };
})();
