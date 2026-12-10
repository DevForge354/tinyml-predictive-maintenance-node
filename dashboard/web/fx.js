/*
 * fx.js: visual effects for the web dashboard (no dependencies).
 *
 *  - Live wallpaper: an animated canvas behind the cards, one style per theme, that
 *    reacts to the machine state (calm when normal, faster and tinted by the fault
 *    colour for imbalance/loose; imbalance wobbles at a steady "1X" rhythm, loose
 *    rattles; dimmed when idle or offline).
 *  - Alert pop-ups: a large alert card for each debounced fault event, a glowing
 *    screen edge in the fault colour, a "back to normal" pop-up when a fault clears,
 *    and notices when the node goes offline / comes back. Optional sound and desktop
 *    notifications. A "Test alert" button previews the pop-up, clearly labelled TEST.
 *
 * Every switch is in Settings -> Effects and remembered in localStorage. Respects
 * prefers-reduced-motion (static wallpaper, no pulsing). All text from MQTT is set with
 * textContent, never innerHTML.
 *
 * API used by app.js: PdmFx.setTheme(name), PdmFx.setState(state),
 * PdmFx.fault(ev, time), PdmFx.cleared(ev, time).
 */
(function () {
  "use strict";

  const prefersReducedMotion = window.matchMedia("(prefers-reduced-motion: reduce)").matches;

  /* ------------------------------------------------------------ settings */
  const DEFAULTS = { bg: true, alerts: true, sound: false, notify: false };
  const settings = { ...DEFAULTS };
  try {
    Object.assign(settings, JSON.parse(localStorage.getItem("pdm_fx") || "{}"));
  } catch {
    /* ignore */
  }
  function saveSettings() {
    try {
      localStorage.setItem("pdm_fx", JSON.stringify(settings));
    } catch {
      /* ignore */
    }
  }

  /* ------------------------------------------------------------ elements */
  const canvas = document.createElement("canvas");
  canvas.id = "fx-bg";
  canvas.setAttribute("aria-hidden", "true");
  const vignette = document.createElement("div");
  vignette.id = "fx-vignette";
  vignette.setAttribute("aria-hidden", "true");
  const alertHost = document.createElement("div");
  alertHost.id = "fx-alert-host";
  alertHost.setAttribute("aria-live", "assertive");
  const noticeHost = document.createElement("div");
  noticeHost.id = "fx-notice-host";
  noticeHost.setAttribute("aria-live", "polite");
  document.body.prepend(canvas, vignette);
  document.body.append(alertHost, noticeHost);

  const ctx = canvas.getContext("2d");
  let theme = "industrial";
  let state = "waiting";
  let colors = { accent: "#38bdf8", tint: "#38bdf8", text: "#8ea0ba" };

  function cssVar(name, fallback) {
    const v = getComputedStyle(document.documentElement).getPropertyValue(name).trim();
    return v || fallback;
  }

  function refreshColors() {
    const accent = cssVar("--accent", "#38bdf8");
    const stateVar = { normal: "--c-normal", imbalance: "--c-imbalance", loose: "--c-loose",
                       idle: "--c-idle", offline: "--c-offline" }[state];
    colors = {
      accent,
      tint: stateVar ? cssVar(stateVar, accent) : accent,
      text: cssVar("--text-secondary", "#8ea0ba"),
    };
  }

  function isReplay() {
    const banner = document.getElementById("replay-banner");
    return !!banner && !banner.classList.contains("hidden");
  }

  /* ------------------------------------------------------- colour helpers */
  function rgba(color, alpha) {
    // Accepts #rgb, #rrggbb or rgb()/rgba() strings from the CSS variables.
    const c = color.trim();
    let r = 56, g = 189, b = 248;
    if (c.startsWith("#")) {
      const hex = c.length === 4 ? c.slice(1).split("").map((x) => x + x).join("") : c.slice(1, 7);
      r = parseInt(hex.slice(0, 2), 16);
      g = parseInt(hex.slice(2, 4), 16);
      b = parseInt(hex.slice(4, 6), 16);
    } else {
      const m = c.match(/[\d.]+/g);
      if (m && m.length >= 3) [r, g, b] = m.map(Number);
    }
    return `rgba(${r}, ${g}, ${b}, ${alpha})`;
  }

  /* ---------------------------------------------------------- wallpaper */
  // Motion per state: speed multiplier, intensity (0..1) of the fault colour.
  const MOTION = {
    waiting:   { speed: 0.6, fault: 0 },
    normal:    { speed: 1.0, fault: 0 },
    imbalance: { speed: 1.8, fault: 0.8 },
    loose:     { speed: 2.4, fault: 1.0 },
    idle:      { speed: 0.6, fault: 0 },
    offline:   { speed: 0.45, fault: 0 },
  };

  let W = 0, H = 0, dpr = 1;
  let particles = [];
  let blobs = [];
  let t = 0;            // animation time (s), scaled by the state speed
  let lastFrame = 0;
  let rafId = null;

  function resize() {
    dpr = Math.min(window.devicePixelRatio || 1, 1.5);
    W = window.innerWidth;
    H = window.innerHeight;
    canvas.width = Math.round(W * dpr);
    canvas.height = Math.round(H * dpr);
    canvas.style.width = W + "px";
    canvas.style.height = H + "px";
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    const n = Math.min(130, Math.round((W * H) / 15000));
    particles = Array.from({ length: n }, () => ({
      x: Math.random() * W,
      y: Math.random() * H,
      vx: (Math.random() - 0.5) * 30,
      vy: (Math.random() - 0.5) * 30,
      r: 1.4 + Math.random() * 2.2,
      ph: Math.random() * Math.PI * 2,
    }));
    blobs = Array.from({ length: 5 }, (_, i) => ({
      x: Math.random() * W,
      y: Math.random() * H,
      r: Math.max(W, H) * (0.22 + Math.random() * 0.18),
      sx: 0.03 + Math.random() * 0.05,
      sy: 0.03 + Math.random() * 0.05,
      ph: i * 1.3,
    }));
    drawFrame(0);
  }

  // Displacement that makes the fault visible in the wallpaper itself.
  function faultOffset(p) {
    if (state === "imbalance") {
      // steady once-per-revolution wobble (1X)
      return [Math.sin(t * 6 + p.ph) * 2.2, Math.cos(t * 6 + p.ph) * 2.2];
    }
    if (state === "loose") {
      // irregular rattling (impacts, broadband)
      return [(Math.random() - 0.5) * 3.2, (Math.random() - 0.5) * 3.2];
    }
    return [0, 0];
  }

  function drawIndustrial(dt) {
    const m = MOTION[state] || MOTION.waiting;
    const lineCol = m.fault ? colors.tint : colors.accent;
    // soft glow clouds behind the network
    blobs.slice(0, 3).forEach((b, i) => {
      const x = b.x + Math.sin(t * b.sx * 4 + b.ph) * W * 0.12;
      const y = b.y + Math.cos(t * b.sy * 4 + b.ph) * H * 0.12;
      const col = i === 0 ? lineCol : colors.accent;
      const g = ctx.createRadialGradient(x, y, 0, x, y, b.r * 0.9);
      g.addColorStop(0, rgba(col, 0.16 + 0.12 * m.fault));
      g.addColorStop(1, rgba(col, 0));
      ctx.fillStyle = g;
      ctx.fillRect(0, 0, W, H);
    });
    for (const p of particles) {
      p.x += p.vx * dt * m.speed;
      p.y += p.vy * dt * m.speed;
      if (p.x < -20) p.x = W + 20; else if (p.x > W + 20) p.x = -20;
      if (p.y < -20) p.y = H + 20; else if (p.y > H + 20) p.y = -20;
    }
    const pts = particles.map((p) => {
      const [ox, oy] = faultOffset(p);
      return [p.x + ox, p.y + oy, p.r];
    });
    const maxD = 170;
    for (let i = 0; i < pts.length; i++) {
      for (let j = i + 1; j < pts.length; j++) {
        const dx = pts[i][0] - pts[j][0];
        const dy = pts[i][1] - pts[j][1];
        const d2 = dx * dx + dy * dy;
        if (d2 < maxD * maxD) {
          const a = (1 - Math.sqrt(d2) / maxD) * (0.45 + 0.2 * m.fault);
          ctx.strokeStyle = rgba(lineCol, a);
          ctx.lineWidth = 1;
          ctx.beginPath();
          ctx.moveTo(pts[i][0], pts[i][1]);
          ctx.lineTo(pts[j][0], pts[j][1]);
          ctx.stroke();
        }
      }
    }
    for (const [x, y, r] of pts) {
      ctx.fillStyle = rgba(lineCol, 0.9);
      ctx.shadowColor = rgba(lineCol, 0.9);
      ctx.shadowBlur = 8;
      ctx.beginPath();
      ctx.arc(x, y, r, 0, Math.PI * 2);
      ctx.fill();
      ctx.shadowBlur = 0;
    }
  }

  function drawGlass() {
    const m = MOTION[state] || MOTION.waiting;
    ctx.globalCompositeOperation = "lighter";
    blobs.forEach((b, i) => {
      const x = b.x + Math.sin(t * b.sx * 6 + b.ph) * W * 0.18;
      const y = b.y + Math.cos(t * b.sy * 6 + b.ph) * H * 0.18;
      const col = i % 2 === 0 && m.fault ? colors.tint : (i % 3 === 0 ? colors.tint : colors.accent);
      const g = ctx.createRadialGradient(x, y, 0, x, y, b.r);
      g.addColorStop(0, rgba(col, 0.20 + 0.12 * m.fault));
      g.addColorStop(1, rgba(col, 0));
      ctx.fillStyle = g;
      ctx.fillRect(0, 0, W, H);
    });
    ctx.globalCompositeOperation = "source-over";
  }

  function drawLight() {
    const m = MOTION[state] || MOTION.waiting;
    const col = m.fault ? colors.tint : colors.accent;
    for (let k = 0; k < 3; k++) {
      const baseY = H * (0.72 + k * 0.08);
      const amp = 14 + 10 * k + 26 * m.fault;
      ctx.strokeStyle = rgba(col, 0.22 + 0.06 * k + 0.1 * m.fault);
      ctx.lineWidth = 2.5;
      ctx.beginPath();
      for (let x = 0; x <= W; x += 8) {
        let y = baseY + Math.sin(x * 0.006 + t * (0.8 + k * 0.3) + k) * amp;
        if (state === "loose") y += (Math.random() - 0.5) * 6;
        if (x === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
      }
      ctx.stroke();
    }
  }

  function drawBlueprint() {
    const m = MOTION[state] || MOTION.waiting;
    const col = m.fault ? colors.tint : colors.accent;
    // radar sweep in the lower right
    const cx = W * 0.86, cy = H * 0.78, R = Math.min(W, H) * 0.32;
    ctx.strokeStyle = rgba(col, 0.28);
    ctx.lineWidth = 1;
    for (let k = 1; k <= 4; k++) {
      ctx.beginPath();
      ctx.arc(cx, cy, (R * k) / 4, 0, Math.PI * 2);
      ctx.stroke();
    }
    const ang = t * 1.2;
    const sweep = ctx.createConicGradient ? ctx.createConicGradient(ang, cx, cy) : null;
    if (sweep) {
      sweep.addColorStop(0, rgba(col, 0.28 + 0.2 * m.fault));
      sweep.addColorStop(0.12, rgba(col, 0));
      sweep.addColorStop(1, rgba(col, 0));
      ctx.fillStyle = sweep;
      ctx.beginPath();
      ctx.arc(cx, cy, R, 0, Math.PI * 2);
      ctx.fill();
    }
    // scan line
    const sy = ((t * 60) % (H + 80)) - 40;
    const g = ctx.createLinearGradient(0, sy - 30, 0, sy + 2);
    g.addColorStop(0, rgba(col, 0));
    g.addColorStop(1, rgba(col, 0.18 + 0.15 * m.fault));
    ctx.fillStyle = g;
    ctx.fillRect(0, sy - 30, W, 32);
    // a few drifting blips
    particles.slice(0, 24).forEach((p) => {
      const [ox, oy] = faultOffset(p);
      const a = 0.25 + 0.25 * Math.sin(t * 2 + p.ph);
      ctx.fillStyle = rgba(col, Math.max(0, a));
      ctx.fillRect(p.x + ox, p.y + oy, 2, 2);
    });
  }

  function drawFrame(dt) {
    ctx.clearRect(0, 0, W, H);
    if (!settings.bg) return;
    const dim = state === "idle" || state === "offline" ? 0.8 : 1;
    ctx.globalAlpha = dim;
    if (theme === "glass") drawGlass();
    else if (theme === "light") drawLight();
    else if (theme === "blueprint") drawBlueprint();
    else drawIndustrial(dt);
    ctx.globalAlpha = 1;
  }

  function loop(now) {
    rafId = requestAnimationFrame(loop);
    if (now - lastFrame < 33) return;   // ~30 fps is plenty for a background
    const dt = Math.min(0.1, (now - lastFrame) / 1000 || 0);
    lastFrame = now;
    t += dt * (MOTION[state] || MOTION.waiting).speed;
    drawFrame(dt);
  }

  function startLoop() {
    if (prefersReducedMotion || !settings.bg) {
      if (rafId) cancelAnimationFrame(rafId);
      rafId = null;
      drawFrame(0);   // one static frame
      return;
    }
    if (!rafId) {
      lastFrame = performance.now();
      rafId = requestAnimationFrame(loop);
    }
  }

  document.addEventListener("visibilitychange", () => {
    if (document.hidden) {
      if (rafId) cancelAnimationFrame(rafId);
      rafId = null;
    } else {
      startLoop();
    }
  });
  window.addEventListener("resize", resize);

  /* --------------------------------------------------------------- sound */
  let audio = null;
  function beep(freqs, dur = 0.16, gap = 0.06, vol = 0.08) {
    if (!settings.sound) return;
    try {
      audio = audio || new (window.AudioContext || window.webkitAudioContext)();
      let when = audio.currentTime + 0.02;
      for (const f of freqs) {
        const o = audio.createOscillator();
        const g = audio.createGain();
        o.type = "sine";
        o.frequency.value = f;
        g.gain.setValueAtTime(0, when);
        g.gain.linearRampToValueAtTime(vol, when + 0.02);
        g.gain.linearRampToValueAtTime(0, when + dur);
        o.connect(g).connect(audio.destination);
        o.start(when);
        o.stop(when + dur + 0.02);
        when += dur + gap;
      }
    } catch {
      /* audio not available */
    }
  }

  function desktopNotify(title, body) {
    if (!settings.notify || !("Notification" in window) || Notification.permission !== "granted") return;
    if (!document.hidden) return;   // the on-page pop-up is enough when the tab is visible
    try {
      new Notification(title, { body, tag: "pdm-fault" });
    } catch {
      /* ignore */
    }
  }

  /* ------------------------------------------------------------- pop-ups */
  const FAULT_TEXT = {
    imbalance: {
      title: "IMBALANCE DETECTED",
      hint: "Strong once-per-revolution (1X) vibration. Check the rotor / propeller for added or missing mass.",
      severity: "warning",
    },
    loose: {
      title: "LOOSE MOUNT DETECTED",
      hint: "Impacts and broadband vibration. Check the mounting, fasteners and tape.",
      severity: "critical",
    },
  };

  const ICON_WARN =
    '<svg viewBox="0 0 24 24" width="34" height="34" fill="none" stroke="currentColor" stroke-width="2" ' +
    'stroke-linecap="round" stroke-linejoin="round"><path d="M10.3 3.9 1.8 18a2 2 0 0 0 1.7 3h17a2 2 0 0 0 ' +
    '1.7-3L13.7 3.9a2 2 0 0 0-3.4 0z"/><line x1="12" y1="9" x2="12" y2="13"/><line x1="12" y1="17" x2="12.01" y2="17"/></svg>';

  function fmtTime(d) {
    const x = d instanceof Date ? d : new Date();
    return x.toLocaleTimeString([], { hour12: false });
  }

  function chip(text, cls) {
    const s = document.createElement("span");
    s.className = "fx-chip" + (cls ? " " + cls : "");
    s.textContent = text;
    return s;
  }

  /* Whole-screen blink in the alert colour. It keeps blinking for as long as the alert
     card is on screen and stops when it is acknowledged or times out. With reduced
     motion it is a steady tint instead of blinking. Returns a function that stops it. */
  function flashScreen(severity) {
    document.querySelectorAll(".fx-flash").forEach((el) => el.remove());
    const flash = document.createElement("div");
    flash.className = `fx-flash sev-${severity}`;
    flash.setAttribute("aria-hidden", "true");
    document.body.appendChild(flash);
    return () => {
      flash.classList.add("fx-flash-out");
      setTimeout(() => flash.remove(), 400);
    };
  }

  /* Expanding rings from the middle of the screen (fault: alert colour, cleared: green). */
  function shockwave(severity) {
    if (prefersReducedMotion) return;
    const host = document.createElement("div");
    host.className = `fx-shock sev-${severity}`;
    host.setAttribute("aria-hidden", "true");
    for (let i = 0; i < 3; i++) {
      const ring = document.createElement("span");
      ring.style.animationDelay = `${i * 0.22}s`;
      host.appendChild(ring);
    }
    document.body.appendChild(host);
    setTimeout(() => host.remove(), 2000);
  }

  /* Short screen shake for critical (loose) alerts. */
  function shake() {
    if (prefersReducedMotion) return;
    const shell = document.querySelector(".app-shell");
    if (!shell) return;
    shell.classList.remove("fx-shake");
    void shell.offsetWidth;   // restart the animation
    shell.classList.add("fx-shake");
    setTimeout(() => shell.classList.remove("fx-shake"), 700);
  }

  /* One soft green pulse over the whole screen when a fault clears. */
  function okPulse() {
    const p = document.createElement("div");
    p.className = "fx-okpulse";
    p.setAttribute("aria-hidden", "true");
    document.body.appendChild(p);
    setTimeout(() => p.remove(), 1400);
  }

  let activeLiveAlert = null;   // { cls, close } of the live alert on screen, if any

  function showFaultAlert(ev, when, isTest) {
    if (!settings.alerts) return;
    const cls = String(ev.class || "").toLowerCase();
    const info = FAULT_TEXT[cls] || { title: `FAULT: ${cls.toUpperCase()}`, hint: "", severity: "critical" };
    const replay = isReplay();

    alertHost.replaceChildren();   // newest alert replaces the previous one
    const stopFlash = flashScreen(info.severity);
    shockwave(info.severity);
    if (info.severity === "critical") shake();
    const card = document.createElement("div");
    card.className = `fx-alert sev-${info.severity}`;
    card.setAttribute("role", "alertdialog");
    card.setAttribute("aria-label", info.title);

    const icon = document.createElement("div");
    icon.className = "fx-alert-icon";
    icon.innerHTML = ICON_WARN;   // static, trusted SVG

    const main = document.createElement("div");
    main.className = "fx-alert-main";
    const title = document.createElement("div");
    title.className = "fx-alert-title";
    title.textContent = info.title;
    const hint = document.createElement("div");
    hint.className = "fx-alert-hint";
    hint.textContent = info.hint;
    const chips = document.createElement("div");
    chips.className = "fx-alert-chips";
    if (typeof ev.confidence === "number") chips.append(chip(`confidence ${(ev.confidence * 100).toFixed(1)} %`));
    if (typeof ev.health === "number") chips.append(chip(`health ${ev.health.toFixed(1)}`));
    if (ev.window_id !== undefined) chips.append(chip(`window #${ev.window_id}`));
    chips.append(chip(fmtTime(when)));
    if (ev.buffered) chips.append(chip("buffered while offline", "fx-chip-info"));
    if (replay) chips.append(chip("REPLAY", "fx-chip-replay"));
    if (isTest) chips.append(chip("TEST: not a real fault", "fx-chip-test"));
    main.append(title, hint, chips);

    const ack = document.createElement("button");
    ack.type = "button";
    ack.className = "btn fx-alert-ack";
    ack.textContent = "Acknowledge";

    const bar = document.createElement("div");
    bar.className = "fx-alert-progress";

    card.append(icon, main, ack, bar);
    alertHost.append(card);

    const close = () => {
      if (card.classList.contains("fx-out")) return;
      if (activeLiveAlert && activeLiveAlert.close === close) activeLiveAlert = null;
      stopFlash();
      card.classList.add("fx-out");
      setTimeout(() => card.remove(), 260);
    };
    ack.addEventListener("click", close);
    // Replay/test alerts dismiss themselves. Live alerts stay until acknowledged OR until
    // the machine leaves the fault state (idle / normal / offline, see setState), and the
    // whole-screen blink stops after 10 s so it never flashes forever.
    if (replay || isTest) {
      const ms = isTest ? 7000 : 5000;
      bar.style.animationDuration = ms + "ms";
      card.classList.add("fx-timed");
      setTimeout(close, ms);
    } else {
      activeLiveAlert = { cls, close };
      setTimeout(stopFlash, 10000);
    }

    beep(info.severity === "critical" ? [880, 660, 880, 660] : [740, 554]);
    desktopNotify(info.title, info.hint);
  }

  function showNotice(kind, title, text) {
    const n = document.createElement("div");
    n.className = `fx-notice kind-${kind}`;
    const tt = document.createElement("div");
    tt.className = "fx-notice-title";
    tt.textContent = title;
    const tx = document.createElement("div");
    tx.className = "fx-notice-text";
    tx.textContent = text;
    n.append(tt, tx);
    while (noticeHost.children.length >= 3) noticeHost.firstElementChild.remove();
    noticeHost.append(n);
    setTimeout(() => {
      n.classList.add("fx-out");
      setTimeout(() => n.remove(), 260);
    }, 5000);
  }

  /* ------------------------------------------------------------- public */
  const PdmFx = {
    setTheme(name) {
      theme = name;
      refreshColors();
      drawFrame(0);
    },
    setState(next) {
      const prev = state;
      state = next;
      refreshColors();
      document.documentElement.setAttribute("data-fx-state", next);
      // Machine is no longer in a fault (motor stopped, back to normal, node offline,
      // sensor down): take the live alert and its blinking away.
      if (activeLiveAlert && next !== "imbalance" && next !== "loose") {
        activeLiveAlert.close();
        activeLiveAlert = null;
      }
      if (!isReplay()) {
        if (next === "offline" && prev !== "waiting" && prev !== "offline") {
          showNotice("offline", "Node offline", "The broker published the node's last will.");
          beep([440, 330]);
        } else if (prev === "offline" && next !== "waiting" && next !== "offline") {
          showNotice("online", "Node back online", `State: ${next}`);
        }
      }
      if (prefersReducedMotion || !settings.bg) drawFrame(0);
    },
    fault(ev, when) {
      showFaultAlert(ev, when, false);
    },
    cleared(ev, when) {
      if (!settings.alerts) return;
      alertHost.querySelectorAll(".fx-alert").forEach((a) => a.remove());
      document.querySelectorAll(".fx-flash").forEach((f) => f.remove());
      okPulse();
      shockwave("ok");
      const h = typeof ev.health === "number" ? ` · health ${ev.health.toFixed(1)}` : "";
      showNotice("cleared", "Back to normal", `Fault cleared at ${fmtTime(when)}${h}`);
      beep([523, 784], 0.14, 0.04, 0.06);
    },
  };
  window.PdmFx = PdmFx;

  /* ------------------------------------------------------- settings UI */
  function bindToggle(id, key, onChange) {
    const box = document.getElementById(id);
    if (!box) return;
    box.checked = !!settings[key];
    box.addEventListener("change", () => {
      settings[key] = box.checked;
      saveSettings();
      if (onChange) onChange(box.checked, box);
    });
  }

  function initSettingsUi() {
    bindToggle("fx-toggle-bg", "bg", () => startLoop());
    bindToggle("fx-toggle-alerts", "alerts");
    bindToggle("fx-toggle-sound", "sound", (on) => {
      if (on) beep([660, 880], 0.12, 0.04, 0.06);   // the click is the user gesture audio needs
    });
    bindToggle("fx-toggle-notify", "notify", (on, box) => {
      if (on && "Notification" in window && Notification.permission !== "granted") {
        Notification.requestPermission().then((p) => {
          if (p !== "granted") {
            settings.notify = false;
            box.checked = false;
            saveSettings();
          }
        });
      }
    });
    const testBtn = document.getElementById("fx-test-alert");
    if (testBtn) {
      // Each click steps through: imbalance -> loose -> cleared -> imbalance ...
      let step = 0;
      testBtn.addEventListener("click", () => {
        const s = step++ % 3;
        if (s === 2) {
          PdmFx.cleared({ class: "normal", health: 91.4 }, new Date());
          return;
        }
        showFaultAlert(
          { class: s === 0 ? "imbalance" : "loose", confidence: 0.99, health: 12.3, window_id: 0 },
          new Date(),
          true
        );
      });
    }
    if (prefersReducedMotion) {
      const note = document.getElementById("fx-reduced-note");
      if (note) note.classList.remove("hidden");
    }
  }

  /* ------------------------------------------------------- UI polish */
  // Cards fade/slide in one after another when the page opens.
  function introCards() {
    if (prefersReducedMotion) return;
    document.querySelectorAll(".card").forEach((c, i) => {
      c.style.setProperty("--fx-i", i);
      c.classList.add("fx-intro");
      const done = (e) => { if (e.target !== c) return; c.classList.remove("fx-intro"); c.removeEventListener("animationend", done); };
      c.addEventListener("animationend", done);
      setTimeout(() => c.classList.remove("fx-intro"), 1600);   // never leave a card hidden
    });
  }

  // A soft light follows the mouse across each card.
  function initSpotlight() {
    document.addEventListener("pointermove", (e) => {
      const card = e.target.closest && e.target.closest(".card");
      if (!card) return;
      const r = card.getBoundingClientRect();
      card.style.setProperty("--fx-mx", `${e.clientX - r.left}px`);
      card.style.setProperty("--fx-my", `${e.clientY - r.top}px`);
    }, { passive: true });
  }

  // Values glow briefly whenever app.js changes them.
  function initValueGlow() {
    if (prefersReducedMotion || !("MutationObserver" in window)) return;
    const targets = document.querySelectorAll(".metric-val, #state-name, #gauge-value");
    const obs = new MutationObserver((muts) => {
      const seen = new Set();
      muts.forEach((m) => {
        const el = m.target.nodeType === 1 ? m.target : m.target.parentElement;
        const t = el && el.closest(".metric-val, #state-name, #gauge-value");
        if (!t || seen.has(t)) return;
        seen.add(t);
        t.classList.remove("fx-bump");
        void t.getBoundingClientRect();
        t.classList.add("fx-bump");
      });
    });
    targets.forEach((t) => obs.observe(t, { childList: true, characterData: true, subtree: true }));
    document.addEventListener("animationend", (e) => {
      if (e.animationName === "fx-bump") e.target.classList.remove("fx-bump");
    });
  }

  // Ripple from the click point on buttons.
  function initRipples() {
    if (prefersReducedMotion) return;
    document.addEventListener("pointerdown", (e) => {
      const btn = e.target.closest && e.target.closest("button, .btn");
      if (!btn) return;
      const r = btn.getBoundingClientRect();
      const size = Math.max(r.width, r.height) * 2.2;
      const rip = document.createElement("span");
      rip.className = "fx-ripple";
      rip.style.width = rip.style.height = `${size}px`;
      rip.style.left = `${e.clientX - r.left - size / 2}px`;
      rip.style.top = `${e.clientY - r.top - size / 2}px`;
      btn.classList.add("fx-ripple-host");
      btn.appendChild(rip);
      setTimeout(() => rip.remove(), 650);
    });
  }

  document.documentElement.setAttribute("data-fx-state", state);
  refreshColors();
  resize();
  initSettingsUi();
  introCards();
  initSpotlight();
  initValueGlow();
  initRipples();
  startLoop();
})();
