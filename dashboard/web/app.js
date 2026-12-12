(() => {
  "use strict";

  const MAX_TREND_POINTS = 180;
  const MAX_EVENTS = 40;
  const HEALTH_EMA_ALPHA = 2 / (8 + 1); // matches HEALTH_EMA_WINDOWS = 8 in inference.cc
  const DEBOUNCE_WINDOWS = 3;           // matches HEALTH_DEBOUNCE = 3
  const SPINUP_WINDOWS = 8;             // matches SPINUP_WINDOWS = 8 in pipeline.c (start-up guard)
  const DEFAULT_BROKER = "ws://broker.emqx.io:8083/mqtt";
  const ARC_LENGTH = Math.PI * 86;      // radius 86 semicircle (~270.18 px)

  const STATE_META = {
    normal: {
      label: "NORMAL",
      desc: "Operating normally — vibration within baseline",
      svg: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 22s8-4 8-10V5l-8-3-8 3v7c0 6 8 10 8 10z"/><path d="m9 12 2 2 4-4"/></svg>',
    },
    imbalance: {
      label: "IMBALANCE",
      desc: "1X rotational imbalance detected",
      svg: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="9"/><circle cx="14.5" cy="9.5" r="2.2" fill="currentColor"/><path d="M5 12h2M17 12h2M12 5v2M12 17v2"/></svg>',
    },
    loose: {
      label: "LOOSE",
      desc: "Mechanical looseness / broadband impacts",
      svg: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M10.29 3.86 1.82 18a2 2 0 0 0 1.71 3h16.94a2 2 0 0 0 1.71-3L13.71 3.86a2 2 0 0 0-3.42 0z"/><line x1="12" y1="9" x2="12" y2="13"/><line x1="12" y1="17" x2="12.01" y2="17"/></svg>',
    },
    idle: {
      label: "IDLE",
      desc: "Motor off — below running power gate",
      svg: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="9"/><line x1="10" y1="9" x2="10" y2="15"/><line x1="14" y1="9" x2="14" y2="15"/></svg>',
    },
    offline: {
      label: "OFFLINE",
      desc: "Node offline (MQTT last will)",
      svg: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><line x1="2" y1="2" x2="22" y2="22"/><path d="M8.5 16.5a5 5 0 0 1 7 0"/><path d="M2 8.82a15 15 0 0 1 4.17-2.65"/><path d="M10.66 5c4.01-.36 8.14.9 11.34 3.76"/><path d="M16.85 11.25a10 10 0 0 1 2.22 1.68"/><path d="M5 12.86a10 10 0 0 1 5.17-2.89"/><line x1="12" y1="20" x2="12.01" y2="20"/></svg>',
    },
    sensor: {
      label: "SENSOR DOWN",
      desc: "Node online but no new windows from the MPU. Power-cycle the node (unplug USB for 5 s).",
      svg: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><rect x="6" y="6" width="12" height="12" rx="2"/><path d="M9 2v4M15 2v4M9 18v4M15 18v4M2 9h4M2 15h4M18 9h4M18 15h4"/><line x1="9" y1="9" x2="15" y2="15"/><line x1="15" y1="9" x2="9" y2="15"/></svg>',
    },
    waiting: {
      label: "WAITING",
      desc: "Connect to a node or load a replay log",
      svg: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="9"/><polyline points="12 7 12 12 15.5 14"/></svg>',
    },
  };

  /* ---------------- DOM References ---------------- */
  const el = {
    connDot: document.getElementById("conn-dot"),
    barBroker: document.getElementById("bar-broker"),
    barNode: document.getElementById("bar-node"),
    barStatus: document.getElementById("bar-status"),
    barLastMsg: document.getElementById("bar-last-msg"),
    themeSelect: document.getElementById("theme-select"),
    btnRecord: document.getElementById("btn-record"),
    btnRecordLabel: document.getElementById("btn-record-label"),
    btnReplay: document.getElementById("btn-replay"),
    replayFile: document.getElementById("replay-file"),
    btnSettings: document.getElementById("btn-settings"),
    settingsPanel: document.getElementById("settings-panel"),
    settingsForm: document.getElementById("settings-form"),
    inputBroker: document.getElementById("input-broker"),
    inputNodeId: document.getElementById("input-node-id"),
    btnConnect: document.getElementById("btn-connect"),
    btnDisconnect: document.getElementById("btn-disconnect"),
    settingsError: document.getElementById("settings-error"),
    replayBanner: document.getElementById("replay-banner"),
    replayStatusText: document.getElementById("replay-status-text"),
    replaySpeed: document.getElementById("replay-speed"),
    btnReplayPause: document.getElementById("btn-replay-pause"),
    btnReplayStop: document.getElementById("btn-replay-stop"),
    stateCard: document.getElementById("state-card"),
    stateSource: document.getElementById("state-source"),
    stateIcon: document.getElementById("state-icon"),
    stateName: document.getElementById("state-name"),
    stateDesc: document.getElementById("state-desc"),
    stateTopic: document.getElementById("state-topic"),
    stateUptime: document.getElementById("state-uptime"),
    gaugeFill: document.getElementById("gauge-fill"),
    gaugeNeedle: document.getElementById("gauge-needle"),
    gaugeValue: document.getElementById("gauge-value"),
    gaugeNote: document.getElementById("gauge-note"),
    healthChart: document.getElementById("health-chart"),
    eventList: document.getElementById("event-list"),
    eventsEmpty: document.getElementById("events-empty"),
    metricsStatus: document.getElementById("metrics-status"),
    metricsWaiting: document.getElementById("metrics-waiting"),
    mRate: document.getElementById("m-rate"),
    mWindows: document.getElementById("m-windows"),
    mInfer: document.getElementById("m-infer"),
    mFeat: document.getElementById("m-feat"),
    mLosses: document.getElementById("m-losses"),
    mErrors: document.getElementById("m-errors"),
    mHeap: document.getElementById("m-heap"),
    mHeapMin: document.getElementById("m-heap-min"),
    mRssi: document.getElementById("m-rssi"),
    mWifi: document.getElementById("m-wifi"),
    mUptime: document.getElementById("m-uptime"),
    mIdle: document.getElementById("m-idle"),
    mEvents: document.getElementById("m-events"),
    mEvDrop: document.getElementById("m-ev-drop"),
    toastHost: document.getElementById("toast-host"),
  };

  /* ---------------- Runtime State ---------------- */
  let mqttClient = null;
  let currentNodeId = "";
  let currentBroker = DEFAULT_BROKER;
  let currentState = "waiting";
  // Sensor-stall detection: the node keeps publishing status/metrics even when the MPU
  // has locked up, so we watch whether the window counter in metrics still advances.
  let prevMetrics = null;
  let sensorStalled = false;
  let lastStatusState = "waiting";
  let insightClock = null;   // timestamp of the message being handled (for insights.js)
  let isRecording = false;
  let recordedMessages = [];

  let replayTimer = null;
  let replayRecords = [];
  let replayIdx = 0;
  let replayPaused = false;
  let replayFilename = "";

  const trendLabels = [];
  const trendValues = [];
  const trendPointColors = [];
  const trendPointRadii = [];
  let healthChart = null;

  /* ---------------- Utilities ---------------- */
  function validateNodeId(raw) {
    const id = (raw || "").trim();
    if (!id) {
      throw new Error("Node ID is required.");
    }
    if (/[#+\/\s]/.test(id)) {
      throw new Error("Node ID cannot contain wildcards (#, +), slashes, or spaces.");
    }
    return id;
  }

  function validateBrokerUrl(raw) {
    const uri = (raw || "").trim();
    if (!/^wss?:\/\/.+/i.test(uri)) {
      throw new Error("Broker URL must start with ws:// or wss://");
    }
    return uri;
  }

  function formatLocalTime(dateObj) {
    return dateObj.toLocaleTimeString([], {
      hour12: false,
      hour: "2-digit",
      minute: "2-digit",
      second: "2-digit",
    });
  }

  function formatUptime(sec) {
    if (sec === null || sec === undefined || Number.isNaN(Number(sec))) return "—";
    const s = Math.max(0, Math.floor(Number(sec)));
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    const rem = s % 60;
    if (h > 0) return `${h}h ${m}m ${rem}s`;
    if (m > 0) return `${m}m ${rem}s`;
    return `${rem}s`;
  }

  function formatMsgTime(tsSec, fallbackDate) {
    if (typeof tsSec === "number" && tsSec > 1700000000) {
      return new Date(tsSec * 1000);
    }
    return fallbackDate || new Date();
  }

  function cssVar(name) {
    return getComputedStyle(document.documentElement).getPropertyValue(name).trim();
  }

  /* ---------------- Chart & Gauge ---------------- */
  function initChart() {
    if (typeof Chart === "undefined") {
      return;
    }
    const ctx = el.healthChart.getContext("2d");
    healthChart = new Chart(ctx, {
      type: "line",
      data: {
        labels: trendLabels,
        datasets: [{
          label: "Health",
          data: trendValues,
          borderColor: cssVar("--chart-line"),
          backgroundColor: cssVar("--chart-fill"),
          fill: true,
          borderWidth: 2.2,
          tension: 0.25,
          spanGaps: false,
          pointBackgroundColor: trendPointColors,
          pointBorderColor: trendPointColors,
          pointRadius: trendPointRadii,
          pointHoverRadius: 5,
        }],
      },
      options: {
        responsive: true,
        maintainAspectRatio: false,
        animation: { duration: 180 },
        plugins: {
          legend: { display: false },
          tooltip: {
            callbacks: {
              label: (ctxItem) => ctxItem.raw === null ? "motor off / offline" : `Health: ${Number(ctxItem.raw).toFixed(1)}`,
            },
          },
        },
        scales: {
          x: {
            ticks: { color: cssVar("--chart-tick"), maxTicksLimit: 7, maxRotation: 0, font: { size: 11 } },
            grid: { color: cssVar("--chart-grid") },
          },
          y: {
            min: 0,
            max: 100,
            ticks: { color: cssVar("--chart-tick"), stepSize: 25, font: { size: 11 } },
            grid: { color: cssVar("--chart-grid") },
          },
        },
      },
    });
  }

  function applyChartTheme() {
    if (!healthChart) return;
    const ds = healthChart.data.datasets[0];
    ds.borderColor = cssVar("--chart-line");
    ds.backgroundColor = cssVar("--chart-fill");
    healthChart.options.scales.x.ticks.color = cssVar("--chart-tick");
    healthChart.options.scales.x.grid.color = cssVar("--chart-grid");
    healthChart.options.scales.y.ticks.color = cssVar("--chart-tick");
    healthChart.options.scales.y.grid.color = cssVar("--chart-grid");
    healthChart.update("none");
    if (window.PdmInsights) window.PdmInsights.setTheme();
    if (window.PdmQnx) window.PdmQnx.setTheme();
  }

  function updateGauge(health, state) {
    el.gaugeFill.style.strokeDasharray = `${ARC_LENGTH}`;
    if (state === "idle" || state === "offline" || state === "waiting" || state === "sensor" ||
        health === null || health === undefined) {
      el.gaugeFill.style.strokeDashoffset = `${ARC_LENGTH}`;
      el.gaugeFill.style.stroke = cssVar("--c-idle");
      el.gaugeNeedle.setAttribute("transform", "rotate(-90 110 122)");
      el.gaugeValue.textContent = "—";
      if (state === "idle") {
        el.gaugeNote.textContent = "motor off";
      } else if (state === "offline") {
        el.gaugeNote.textContent = "node offline";
      } else if (state === "sensor") {
        el.gaugeNote.textContent = "sensor down";
      } else {
        el.gaugeNote.textContent = "awaiting data";
      }
      return;
    }

    const clamped = Math.max(0, Math.min(100, Number(health)));
    const frac = clamped / 100;
    const offset = ARC_LENGTH * (1 - frac);
    const angle = -90 + frac * 180;

    let color = cssVar("--c-normal");
    if (clamped < 40) color = cssVar("--c-loose");
    else if (clamped < 75) color = cssVar("--c-imbalance");

    el.gaugeFill.style.strokeDashoffset = `${offset.toFixed(2)}`;
    el.gaugeFill.style.stroke = color;
    el.gaugeNeedle.setAttribute("transform", `rotate(${angle.toFixed(1)} 110 122)`);
    el.gaugeValue.textContent = clamped.toFixed(1);
    el.gaugeNote.textContent = "out of 100";
  }

  function pushTrendPoint(timeObj, healthVal, eventKind) {
    trendLabels.push(formatLocalTime(timeObj));
    trendValues.push(healthVal);
    if (eventKind === "fault") {
      trendPointColors.push(cssVar("--c-loose"));
      trendPointRadii.push(5);
    } else if (eventKind === "cleared") {
      trendPointColors.push(cssVar("--c-normal"));
      trendPointRadii.push(5);
    } else {
      trendPointColors.push(cssVar("--chart-line"));
      trendPointRadii.push(0);
    }

    while (trendLabels.length > MAX_TREND_POINTS) {
      trendLabels.shift();
      trendValues.shift();
      trendPointColors.shift();
      trendPointRadii.shift();
    }
    if (healthChart) {
      healthChart.update("none");
    }
  }

  function resetDashboardVisuals() {
    insightClock = null;
    if (window.PdmInsights) window.PdmInsights.reset();
    if (window.PdmQnx) window.PdmQnx.reset();
    prevMetrics = null;
    sensorStalled = false;
    lastStatusState = "waiting";
    trendLabels.length = 0;
    trendValues.length = 0;
    trendPointColors.length = 0;
    trendPointRadii.length = 0;
    if (healthChart) healthChart.update("none");

    el.eventList.replaceChildren(el.eventsEmpty);
    el.eventsEmpty.classList.remove("hidden");

    setMachineState("waiting", "waiting", null);
    updateGauge(null, "waiting");

    el.metricsStatus.textContent = "waiting for metrics (every 60 s)";
    el.metricsWaiting.classList.remove("hidden");
    el.mRate.textContent = "—";
    el.mWindows.textContent = "windows: —";
    el.mInfer.textContent = "—";
    el.mFeat.textContent = "—";
    el.mLosses.textContent = "—";
    el.mErrors.textContent = "read_err: — · down: —";
    el.mHeap.textContent = "—";
    el.mHeapMin.textContent = "min: —";
    el.mRssi.textContent = "—";
    el.mWifi.textContent = "disconnects: —";
    el.mUptime.textContent = "—";
    el.mIdle.textContent = "idle windows: —";
    el.mEvents.textContent = "—";
    el.mEvDrop.textContent = "ring dropped: —";
  }

  /* ---------------- UI Updaters (DOM-escaped via textContent) ---------------- */
  function setMachineState(rawState, sourceLabel, uptimeSec) {
    const key = STATE_META[rawState] ? rawState : "waiting";
    const meta = STATE_META[key];
    const changed = key !== currentState;
    currentState = key;
    if (window.PdmInsights) window.PdmInsights.state(key, insightClock || new Date());
    if (window.PdmQnx) window.PdmQnx.nodeState(key);

    el.stateCard.setAttribute("data-state", key);
    el.stateName.textContent = meta.label;
    el.stateDesc.textContent = meta.desc;
    el.stateIcon.innerHTML = meta.svg; // static trusted SVG from STATE_META
    el.stateSource.textContent = sourceLabel || key;
    if (uptimeSec !== null && uptimeSec !== undefined) {
      el.stateUptime.textContent = `Uptime: ${formatUptime(uptimeSec)}`;
    } else if (key === "waiting" || key === "offline") {
      el.stateUptime.textContent = "Uptime: —";
    }

    if (changed) {
      el.stateCard.classList.remove("state-pulse");
      void el.stateCard.offsetWidth;
      el.stateCard.classList.add("state-pulse");
      if (window.PdmFx) window.PdmFx.setState(key);   // wallpaper + online/offline notices
    }
  }

  function showFaultToast(ev) {
    const toast = document.createElement("div");
    toast.className = "toast";

    const title = document.createElement("div");
    title.className = "toast-title";
    title.textContent = `FAULT: ${String(ev.class || "unknown").toUpperCase()}`;

    const body = document.createElement("div");
    const confStr = typeof ev.confidence === "number" && ev.confidence > 0
      ? ` · p=${ev.confidence.toFixed(2)}`
      : "";
    const bufStr = ev.buffered ? " · buffered while offline" : "";
    body.textContent = `win #${ev.window_id ?? "—"} · health ${Number(ev.health ?? 0).toFixed(1)}${confStr}${bufStr}`;

    toast.append(title, body);
    // Keep at most 3 toasts visible at once (especially during 5x replay)
    while (el.toastHost.children.length >= 3) {
      el.toastHost.firstElementChild.remove();
    }
    el.toastHost.appendChild(toast);
    setTimeout(() => {
      toast.remove();
    }, 4200);
  }

  function appendEventItem(ev, timeObj, suppressToast) {
    if (window.PdmInsights) window.PdmInsights.event(ev, timeObj);
    el.eventsEmpty.classList.add("hidden");
    const isFault = ev.event === "fault";

    const row = document.createElement("div");
    row.className = `event-item ${isFault ? "is-fault" : "is-cleared"} is-new`;

    const kindSpan = document.createElement("span");
    kindSpan.className = "ev-kind";
    kindSpan.textContent = isFault ? "FAULT" : "CLEARED";

    const mainSpan = document.createElement("div");
    mainSpan.className = "ev-main";

    const clsSpan = document.createElement("span");
    clsSpan.className = "ev-cls";
    clsSpan.textContent = String(ev.class || "?");

    const detailSpan = document.createElement("span");
    detailSpan.className = "ev-detail";
    const conf = typeof ev.confidence === "number" && ev.confidence > 0
      ? `p=${ev.confidence.toFixed(2)} `
      : "";
    const hVal = typeof ev.health === "number" ? ev.health.toFixed(1) : "—";
    detailSpan.textContent = `${conf}h=${hVal} win=${ev.window_id ?? "—"}`;

    mainSpan.append(clsSpan, detailSpan);

    if (ev.buffered) {
      const bufBadge = document.createElement("span");
      bufBadge.className = "ev-buffered";
      bufBadge.textContent = "buffered while offline";
      mainSpan.appendChild(bufBadge);
    }

    const timeSpan = document.createElement("span");
    timeSpan.className = "ev-time";
    timeSpan.textContent = formatLocalTime(timeObj);

    row.append(kindSpan, mainSpan, timeSpan);
    el.eventList.prepend(row);

    while (el.eventList.children.length > MAX_EVENTS + 1) {
      const last = el.eventList.lastElementChild;
      if (last && last !== el.eventsEmpty) last.remove();
      else break;
    }

    if (!suppressToast) {
      if (window.PdmFx) {
        // Large alert pop-up for faults, "back to normal" notice for cleared (fx.js)
        if (isFault) window.PdmFx.fault(ev, timeObj);
        else window.PdmFx.cleared(ev, timeObj);
      } else if (isFault) {
        showFaultToast(ev);
      }
    }
  }

  function updateMetricsTiles(m) {
    el.metricsWaiting.classList.add("hidden");
    el.metricsStatus.textContent = `uptime ${formatUptime(m.uptime_s)}`;

    el.mRate.textContent = typeof m.rate_hz === "number" ? `${m.rate_hz.toFixed(1)} Hz` : "—";
    el.mWindows.textContent = `windows: ${m.windows ?? "—"}`;
    el.mInfer.textContent = typeof m.infer_us === "number" ? `${m.infer_us} us` : "—";
    el.mFeat.textContent = typeof m.feat_us === "number" ? `${m.feat_us} us` : "—";

    const drp = m.dropped ?? "—";
    const ovr = m.overruns ?? "—";
    el.mLosses.textContent = `${drp} / ${ovr}`;
    el.mErrors.textContent = `read_err: ${m.read_err ?? "—"} · down: ${m.sensor_down ?? "—"}`;

    el.mHeap.textContent = typeof m.free_heap === "number" ? `${(m.free_heap / 1024).toFixed(1)} KB` : "—";
    el.mHeapMin.textContent = typeof m.min_free_heap === "number" ? `min: ${(m.min_free_heap / 1024).toFixed(1)} KB` : "min: —";

    el.mRssi.textContent = typeof m.rssi === "number" && m.rssi !== 0 ? `${m.rssi} dBm` : "—";
    const reconn = typeof m.last_mqtt_reconnect_ms === "number" && m.last_mqtt_reconnect_ms > 0
      ? ` · last ${m.last_mqtt_reconnect_ms} ms`
      : "";
    el.mWifi.textContent = `disconnects: ${m.wifi_disconnects ?? "—"}${reconn}`;

    el.mUptime.textContent = formatUptime(m.uptime_s);
    el.mIdle.textContent = `idle windows: ${m.idle ?? "—"}`;

    el.mEvents.textContent = `${m.events_sent ?? "—"} / ${m.events_buffered ?? "—"}`;
    el.mEvDrop.textContent = `ring dropped: ${m.events_dropped ?? "—"}`;
  }

  /* ---------------- Shared MQTT Message Handler ---------------- */
  function handleMqttMessage(topic, payloadText, fallbackDate, suppressToast) {
    let data;
    try {
      data = JSON.parse(payloadText);
    } catch {
      return;
    }
    if (!data || typeof data !== "object") return;

    const parts = String(topic).split("/");
    const kind = parts[parts.length - 1];
    if (parts.length >= 4 && parts[2] === "qnx") {
      // pdm/<id>/qnx/{result,event,status,metrics}: the QNX gateway, its own panel (qnx.js).
      // Must not reach the node handlers below: qnx/status is not the ESP32's status.
      if (window.PdmQnx) window.PdmQnx.message(kind, data, formatMsgTime(data.ts, fallbackDate));
      return;
    }
    const msgDate = formatMsgTime(data.ts, fallbackDate);
    insightClock = msgDate;
    el.barLastMsg.textContent = formatLocalTime(msgDate);

    if (kind === "status") {
      lastStatusState = String(data.state || "waiting");
      if (lastStatusState === "offline") sensorStalled = false;   // reboot resets counters
      const state = sensorStalled ? "sensor" : lastStatusState;
      const health = typeof data.health === "number" ? data.health : null;
      setMachineState(state, "mqtt status", data.uptime_s);
      updateGauge(health, state);
      if (state === "idle" || state === "offline" || state === "sensor") {
        pushTrendPoint(msgDate, null, null);
      } else if (health !== null) {
        pushTrendPoint(msgDate, health, null);
      }
    } else if (kind === "event") {
      const health = typeof data.health === "number" ? data.health : null;
      appendEventItem(data, msgDate, suppressToast);
      if (currentState !== "idle" && currentState !== "offline" && health !== null) {
        updateGauge(health, currentState);
        pushTrendPoint(msgDate, health, data.event);
      }
    } else if (kind === "metrics") {
      updateMetricsTiles(data);
      if (window.PdmInsights) window.PdmInsights.metrics(data, msgDate);
      checkSensorStall(data);
    }
  }

  function checkSensorStall(m) {
    if (typeof m.windows !== "number" || typeof m.uptime_s !== "number") return;
    const prev = prevMetrics;
    prevMetrics = { windows: m.windows, uptime_s: m.uptime_s };
    if (!prev || m.uptime_s < prev.uptime_s) {   // first sample, or the node rebooted
      if (sensorStalled) {
        sensorStalled = false;
        setMachineState(lastStatusState, "mqtt status", m.uptime_s);
      }
      return;
    }
    const stalled = m.windows === prev.windows && m.uptime_s - prev.uptime_s >= 30;
    if (stalled === sensorStalled) return;
    sensorStalled = stalled;
    setMachineState(stalled ? "sensor" : lastStatusState, stalled ? "metrics" : "mqtt status", m.uptime_s);
    if (stalled) updateGauge(null, "sensor");
  }

  /* ---------------- Live MQTT Connection ---------------- */
  function setConnectionStatus(statusKey, text) {
    el.barStatus.setAttribute("data-status", statusKey);
    el.barStatus.textContent = text;
    el.connDot.classList.remove("online", "replay");
    if (statusKey === "connected") el.connDot.classList.add("online");
    else if (statusKey === "replay") el.connDot.classList.add("replay");
  }

  function stopLiveMqtt() {
    if (isRecording) {
      stopRecordingAndDownload();
    }
    if (mqttClient) {
      try {
        mqttClient.end(true);
      } catch {
        // ignore close errors
      }
      mqttClient = null;
    }
    el.btnDisconnect.disabled = true;
    el.btnRecord.disabled = true;
  }

  function connectLive(brokerUrl, nodeId) {
    stopReplay(false);
    stopLiveMqtt();
    resetDashboardVisuals();

    currentBroker = brokerUrl;
    currentNodeId = nodeId;
    // Exact topics: not pdm/<id>/# (that would also download the ~6 KB/s binary raw windows).
    const topic = ["status", "event", "metrics", "qnx/+"].map((t) => `pdm/${nodeId}/${t}`);

    el.barBroker.textContent = brokerUrl;
    el.barNode.textContent = nodeId;
    el.stateTopic.textContent = `pdm/${nodeId}/status`;
    setConnectionStatus("connecting", "Connecting…");

    // Persist connection parameters in URL without reloading
    const url = new URL(window.location.href);
    url.searchParams.set("id", nodeId);
    url.searchParams.set("broker", brokerUrl);
    window.history.replaceState(null, "", url.toString());

    if (typeof mqtt === "undefined") {
      setConnectionStatus("disconnected", "mqtt.js unavailable");
      el.settingsError.textContent = "Failed to load mqtt.js from CDN.";
      return;
    }

    el.settingsError.textContent = "";
    mqttClient = mqtt.connect(brokerUrl, {
      clientId: `pdm-web-${Math.random().toString(16).slice(2, 10)}`,
      clean: true,
      reconnectPeriod: 3000,
      connectTimeout: 10000,
    });

    el.btnDisconnect.disabled = false;

    mqttClient.on("connect", () => {
      setConnectionStatus("connected", "Connected");
      el.btnRecord.disabled = false;
      mqttClient.subscribe(topic, { qos: 1 }, (err) => {
        if (err) {
          el.settingsError.textContent = `Subscribe failed: ${err.message}`;
        }
      });
    });

    mqttClient.on("reconnect", () => {
      setConnectionStatus("connecting", "Reconnecting…");
    });

    mqttClient.on("close", () => {
      if (mqttClient) {
        setConnectionStatus("disconnected", "Disconnected");
      }
    });

    mqttClient.on("error", (err) => {
      el.settingsError.textContent = `MQTT error: ${err?.message || "connection failed"}`;
    });

    mqttClient.on("message", (msgTopic, payloadBuf) => {
      const payloadStr = payloadBuf.toString();
      if (isRecording) {
        let parsedPayload = payloadStr;
        try {
          parsedPayload = JSON.parse(payloadStr);
        } catch {
          // keep raw string
        }
        recordedMessages.push({
          t: Date.now(),
          topic: msgTopic,
          payload: parsedPayload,
        });
        el.btnRecordLabel.textContent = `Stop (${recordedMessages.length})`;
      }
      handleMqttMessage(msgTopic, payloadStr, new Date(), false);
    });
  }

  /* ---------------- Live JSONL Recording ---------------- */
  function stopRecordingAndDownload() {
    isRecording = false;
    el.btnRecord.classList.remove("btn-recording");
    el.btnRecordLabel.textContent = "Record";

    if (recordedMessages.length > 0) {
      const lines = recordedMessages.map((r) => JSON.stringify(r)).join("\n") + "\n";
      const blob = new Blob([lines], { type: "application/x-ndjson" });
      const a = document.createElement("a");
      const stamp = new Date().toISOString().replace(/[:.]/g, "-").slice(0, 19);
      a.href = URL.createObjectURL(blob);
      a.download = `pdm_session_${currentNodeId || "node"}_${stamp}.jsonl`;
      document.body.appendChild(a);
      a.click();
      a.remove();
      setTimeout(() => URL.revokeObjectURL(a.href), 2000);
    }
    recordedMessages = [];
  }

  el.btnRecord.addEventListener("click", () => {
    if (!mqttClient || !mqttClient.connected) return;
    if (!isRecording) {
      recordedMessages = [];
      isRecording = true;
      el.btnRecord.classList.add("btn-recording");
      el.btnRecordLabel.textContent = "Stop (0)";
    } else {
      stopRecordingAndDownload();
    }
  });

  /* ---------------- Offline Replay (CSV & JSONL) ---------------- */
  function parseLiveCsvToReplayRecords(text) {
    const lines = text.split(/\r?\n/).filter((l) => l.trim().length > 0);
    if (lines.length < 2 || !lines[0].startsWith("window_id,pred,")) {
      throw new Error("Unrecognised CSV header (expected tools/live_eval.py CSV).");
    }
    const headers = lines[0].split(",");
    const idxMap = Object.fromEntries(headers.map((h, i) => [h.trim(), i]));

    // Derive state, health EMA, and debounced events using the exact firmware rules
    let emaStarted = false;
    let emaScore = 100.0;
    let runClass = "normal";
    let runLen = 0;
    let reported = "normal";
    let idleRun = 0;
    let idleTotal = 0;
    let spinupLeft = 0;
    const baseMs = Date.now();
    const records = [];

    for (let i = 1; i < lines.length; i++) {
      const cols = lines[i].split(",");
      if (cols.length < headers.length) continue;

      const wid = parseInt(cols[idxMap.window_id], 10);
      const pred = cols[idxMap.pred].trim();
      const pNormal = parseFloat(cols[idxMap.p_normal]);
      const pImb = parseFloat(cols[idxMap.p_imbalance]);
      const pLoose = parseFloat(cols[idxMap.p_loose]);
      const inferUs = parseInt(cols[idxMap.infer_us], 10) || 0;
      const tMs = (i - 1) * 256;
      const msgTime = new Date(baseMs + tMs);

      let eventPayload = null;
      let displayState = reported;

      if (pred === "idle") {
        runLen = 0;
        spinupLeft = SPINUP_WINDOWS;   // after a stop, the next 8 windows are spin-up
        idleRun++;
        idleTotal++;
        if (idleRun >= DEBOUNCE_WINDOWS) {
          displayState = "idle";
        }
      } else if (spinupLeft > 0) {
        // Firmware start-up guard: spin-up windows move neither health nor events.
        idleRun = 0;
        spinupLeft--;
        displayState = reported;
      } else {
        idleRun = 0;
        const pNormPct = 100.0 * pNormal;
        if (!emaStarted) {
          emaScore = pNormPct;
          emaStarted = true;
        } else {
          emaScore += HEALTH_EMA_ALPHA * (pNormPct - emaScore);
        }

        if (pred === runClass) {
          runLen++;
        } else {
          runClass = pred;
          runLen = 1;
        }

        if (runLen >= DEBOUNCE_WINDOWS && runClass !== reported) {
          reported = runClass;
          displayState = reported;
          const probs = { normal: pNormal, imbalance: pImb, loose: pLoose };
          eventPayload = {
            event: reported === "normal" ? "cleared" : "fault",
            class: reported,
            confidence: probs[reported] ?? 0,
            health: emaScore,
            window_id: wid,
            uptime_s: Math.floor(tMs / 1000),
            buffered: false,
          };
        } else {
          displayState = reported;
        }
      }

      records.push({
        delayMs: 256,
        kind: "csv",
        time: msgTime,
        windowNum: i,
        totalWindows: lines.length - 1,
        uptimeS: Math.floor(tMs / 1000),
        state: displayState,
        health: emaStarted ? emaScore : 100.0,
        inferUs,
        idleTotal,
        eventPayload,
      });
    }
    return records;
  }

  function parseJsonlToReplayRecords(text) {
    const lines = text.split(/\r?\n/).filter((l) => l.trim().length > 0);
    const parsed = [];
    let prevT = null;

    for (const line of lines) {
      let obj;
      try {
        obj = JSON.parse(line);
      } catch {
        continue;
      }
      if (!obj || typeof obj.topic !== "string" || obj.payload === undefined) continue;
      let tMs = null;
      if (typeof obj.t === "number") {
        tMs = obj.t < 1e12 ? obj.t * 1000 : obj.t;
      } else if (typeof obj.t === "string") {
        const ms = Date.parse(obj.t);
        if (!Number.isNaN(ms)) tMs = ms;
      }
      let delayMs = 250;
      if (tMs !== null && prevT !== null) {
        delayMs = Math.max(20, Math.min(4000, tMs - prevT));
      }
      if (tMs !== null) prevT = tMs;

      parsed.push({
        delayMs,
        kind: "mqtt",
        topic: obj.topic,
        payloadText: typeof obj.payload === "string" ? obj.payload : JSON.stringify(obj.payload),
        time: tMs !== null ? new Date(tMs) : new Date(),
      });
    }
    if (parsed.length === 0) {
      throw new Error("No valid JSONL MQTT records found (expected {\"t\":..., \"topic\":..., \"payload\":...}).");
    }
    return parsed;
  }

  function stepReplay() {
    if (replayPaused || replayIdx >= replayRecords.length) {
      if (replayIdx >= replayRecords.length) {
        el.replayStatusText.textContent =
          `Finished ${replayFilename} (${replayRecords.length} records) — Offline replay`;
        el.btnReplayPause.disabled = true;
      }
      return;
    }

    const rec = replayRecords[replayIdx++];
    if (rec.kind === "csv") {
      insightClock = rec.time;
      el.barLastMsg.textContent = formatLocalTime(rec.time);
      setMachineState(rec.state, "csv replay", rec.uptimeS);
      if (rec.state === "idle") {
        updateGauge(null, "idle");
        pushTrendPoint(rec.time, null, null);
      } else {
        updateGauge(rec.health, rec.state);
        pushTrendPoint(rec.time, rec.health, rec.eventPayload ? rec.eventPayload.event : null);
      }
      if (rec.eventPayload) {
        appendEventItem(rec.eventPayload, rec.time, Number(el.replaySpeed.value) >= 5);
      }
      el.metricsWaiting.classList.add("hidden");
      el.metricsStatus.textContent = `CSV replay window ${rec.windowNum}/${rec.totalWindows}`;
      el.mWindows.textContent = `windows: ${rec.windowNum}`;
      el.mInfer.textContent = rec.inferUs > 0 ? `${rec.inferUs} us` : "—";
      el.mUptime.textContent = formatUptime(rec.uptimeS);
      el.mIdle.textContent = `idle windows: ${rec.idleTotal}`;
      el.replayStatusText.textContent =
        `Playing ${replayFilename} (${rec.windowNum}/${rec.totalWindows} windows) — Not live hardware`;
    } else {
      handleMqttMessage(rec.topic, rec.payloadText, rec.time, Number(el.replaySpeed.value) >= 5);
      el.replayStatusText.textContent =
        `Playing ${replayFilename} (${replayIdx}/${replayRecords.length} messages) — Not live hardware`;
    }

    if (replayIdx < replayRecords.length && !replayPaused) {
      const speed = Math.max(1, Number(el.replaySpeed.value) || 2);
      const waitMs = Math.max(15, Math.round(rec.delayMs / speed));
      replayTimer = setTimeout(stepReplay, waitMs);
    } else if (replayIdx >= replayRecords.length) {
      el.replayStatusText.textContent =
        `Finished ${replayFilename} (${replayRecords.length} records) — Offline replay`;
      el.btnReplayPause.disabled = true;
    }
  }

  function startReplay(filename, text) {
    stopLiveMqtt();
    stopReplay(false);
    resetDashboardVisuals();

    try {
      replayRecords = filename.toLowerCase().endsWith(".csv") || text.startsWith("window_id,pred,")
        ? parseLiveCsvToReplayRecords(text)
        : parseJsonlToReplayRecords(text);
    } catch (err) {
      el.settingsError.textContent = err.message;
      el.settingsPanel.classList.remove("hidden");
      return;
    }

    replayFilename = filename;
    replayIdx = 0;
    replayPaused = false;
    el.btnReplayPause.disabled = false;
    el.btnReplayPause.textContent = "Pause";
    el.replayBanner.classList.remove("hidden");
    el.barNode.textContent = `replay:${filename}`;
    el.stateTopic.textContent = filename;
    setConnectionStatus("replay", "Replay Mode");
    stepReplay();
  }

  function stopReplay(resetView = true) {
    if (replayTimer) {
      clearTimeout(replayTimer);
      replayTimer = null;
    }
    replayRecords = [];
    replayIdx = 0;
    replayPaused = false;
    el.replayBanner.classList.add("hidden");
    if (resetView) {
      setConnectionStatus("standby", "Standby");
      el.barNode.textContent = currentNodeId || "—";
      resetDashboardVisuals();
    }
  }

  el.btnReplay.addEventListener("click", () => {
    el.replayFile.value = "";
    el.replayFile.click();
  });

  el.replayFile.addEventListener("change", async (e) => {
    const file = e.target.files?.[0];
    if (!file) return;
    const text = await file.text();
    startReplay(file.name, text);
  });

  el.btnReplayPause.addEventListener("click", () => {
    if (!replayRecords.length) return;
    replayPaused = !replayPaused;
    el.btnReplayPause.textContent = replayPaused ? "Resume" : "Pause";
    if (!replayPaused) {
      stepReplay();
    } else if (replayTimer) {
      clearTimeout(replayTimer);
      replayTimer = null;
    }
  });

  el.btnReplayStop.addEventListener("click", () => {
    stopReplay(true);
  });

  /* ---------------- Theme Switcher ---------------- */
  function setTheme(themeName) {
    const valid = ["industrial", "glass", "light", "blueprint"];
    const chosen = valid.includes(themeName) ? themeName : "industrial";
    document.documentElement.setAttribute("data-theme", chosen);
    el.themeSelect.value = chosen;
    try {
      localStorage.setItem("pdm_dashboard_theme", chosen);
    } catch {
      // ignore storage errors under strict privacy settings
    }
    applyChartTheme();
    if (window.PdmFx) window.PdmFx.setTheme(chosen);
    updateGauge(
      currentState === "idle" || currentState === "offline" || currentState === "waiting"
        ? null
        : parseFloat(el.gaugeValue.textContent),
      currentState
    );
  }

  el.themeSelect.addEventListener("change", (e) => setTheme(e.target.value));

  /* ---------------- Settings Panel ---------------- */
  el.btnSettings.addEventListener("click", () => {
    const hidden = el.settingsPanel.classList.toggle("hidden");
    el.btnSettings.setAttribute("aria-expanded", String(!hidden));
  });

  document.querySelectorAll(".preset-btn").forEach((btn) => {
    btn.addEventListener("click", () => {
      el.inputBroker.value = btn.getAttribute("data-broker") || DEFAULT_BROKER;
    });
  });

  el.settingsForm.addEventListener("submit", (e) => {
    e.preventDefault();
    try {
      const broker = validateBrokerUrl(el.inputBroker.value);
      const id = validateNodeId(el.inputNodeId.value);
      el.settingsPanel.classList.add("hidden");
      el.btnSettings.setAttribute("aria-expanded", "false");
      connectLive(broker, id);
    } catch (err) {
      el.settingsError.textContent = err.message;
    }
  });

  el.btnDisconnect.addEventListener("click", () => {
    stopLiveMqtt();
    setConnectionStatus("disconnected", "Disconnected");
  });

  /* ---------------- Boot ---------------- */
  function init() {
    let savedTheme = "industrial";
    try {
      savedTheme = localStorage.getItem("pdm_dashboard_theme") || "industrial";
    } catch {
      // ignore
    }
    initChart();
    setTheme(savedTheme);
    updateGauge(null, "waiting");

    const params = new URLSearchParams(window.location.search);
    const urlBroker = params.get("broker") || DEFAULT_BROKER;
    const urlId = params.get("id") || "";

    el.inputBroker.value = urlBroker;
    el.inputNodeId.value = urlId;
    el.barBroker.textContent = urlBroker;

    if (urlId) {
      try {
        const broker = validateBrokerUrl(urlBroker);
        const id = validateNodeId(urlId);
        connectLive(broker, id);
      } catch (err) {
        el.settingsError.textContent = err.message;
        el.settingsPanel.classList.remove("hidden");
      }
    }
  }

  init();
})();
