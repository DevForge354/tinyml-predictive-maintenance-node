# Web Dashboard (`dashboard/web`)

Browser-based live MQTT & offline replay dashboard built with plain HTML, CSS, and JavaScript (no build step, no `npm`, no framework). Uses two pinned CDN libraries only:
- `mqtt.js` (`5.17.0`) over WebSockets
- `Chart.js` (`4.4.7`) for the local-time health trend

> **Test status:** **tested with replay** (`data/live/results_live2.csv` in Chrome/Edge at `1280x720` and `1920x1080`, all 4 themes, zero console errors). Live MQTT over WebSockets was not connected to hardware here.

## How to open

Option A — open `dashboard/web/index.html` directly in Chrome or Edge (`file://`), or

Option B — serve locally over HTTP:

```powershell
python -m http.server 8000 -d dashboard/web
```

Then open `http://localhost:8000` in Chrome or Edge.

## URL parameters & Settings

Pass the node ID (12-hex MAC printed at boot as `node id ...`) and WebSocket broker URL directly in the query string:

```text
index.html?id=383e514731dc&broker=ws://broker.hivemq.com:8000/mqtt
```

Or click **Settings** in the top bar to enter them interactively:
- `ws://broker.hivemq.com:8000/mqtt` (default public test broker over WS)
- `wss://broker.hivemq.com:8884/mqtt` (TLS WebSockets)

The dashboard validates the node ID and subscribes **only** to `pdm/<id>/#` (never `#`). All incoming MQTT text is inserted into the DOM via `textContent`.

## Themes

Switch themes live from the **Theme** dropdown (saved in `localStorage` under `pdm_dashboard_theme`):
- **Industrial dark** — control-room dark slate with neon state accents
- **Glass** — frosted translucent cards over a soft pastel gradient
- **Clean light** — minimal white layout suited for reports and printouts
- **Blueprint** — technical cobalt grid with monospace headings and amber/cyan telemetry

Animations (state transitions, fault timeline entry, radial gauge needle) automatically respect `prefers-reduced-motion`.

## Offline Replay & Live Recording

- **Replay (`1x` / `2x` / `5x`):** Click **Replay** and pick either:
  - A `tools/live_eval.py` CSV such as `data/live/results_live2.csv` (derives debounced state/events with the firmware's 3-window rule and health as the 8-window EMA of `100 * P(normal)`), or
  - A `.jsonl` MQTT session capture (`{"t":..., "topic":..., "payload":...}`).
  - A bright **REPLAY** banner stays visible during playback so recordings are never confused with live telemetry. While `idle` or `offline`, health shows `—` (`motor off` / `node offline`).
- **Record:** While connected live to a node, click **Record** to capture all incoming MQTT messages and click **Stop** to download a `.jsonl` file for later offline replay.

## Effects (`fx.js`)

Switch each one in **Settings → Effects** (remembered in the browser):

- **Live wallpaper**: animated background, a different style per theme (particle
  network, glass blobs, soft waves, blueprint radar). It reacts to the machine state:
  calm when normal, a steady wobble for imbalance (like a 1X vibration), a rattle for
  loose, tinted in the fault colour; dimmed when idle or offline. With the operating
  system's "reduce motion" setting it is drawn as a still image.
- **Alert pop-ups**: a large alert card for each fault event (amber for imbalance, red
  for loose) with confidence, health, window and time, plus a glowing screen edge while
  the fault lasts. Live alerts stay until **Acknowledge**; replay alerts dismiss
  themselves and carry a REPLAY label. "Back to normal", "node offline" and "back
  online" appear as small notices at the bottom left.
- **Alert sound** and **desktop notifications** (only when the tab is in the background)
  are off by default.
- **Test alert** shows the pop-up marked "TEST: not a real fault", to preview the style.
