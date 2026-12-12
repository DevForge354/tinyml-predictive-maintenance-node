# TinyML Predictive Maintenance Node

An ESP32 vibration-monitoring node (ESP-IDF v5.5.6, FreeRTOS) that samples an MPU6050/MPU6500 accelerometer at 1 kHz via its data-ready interrupt, extracts 59 time/frequency features (esp-dsp FFT) and runs a 3.6 KB `int8` neural network (TensorFlow Lite Micro) alongside a 13-node decision tree on-device to classify a small DC motor + propeller as **normal**, **imbalance**, **loose mount**, or **idle**, publishing only debounced fault events, a health score, and node metrics over Wi-Fi/MQTT.

> **Demo video / GIF:** not recorded yet. Meanwhile the dashboard can replay the live test without hardware: `python dashboard/dashboard.py --replay data/live/results_live2.csv`.

![System architecture](docs/architecture.svg)

> **QNX 8.0 edge gateway:** the node also streams every raw window to a QNX 8.0 gateway that re-runs the same features and int8 models under SCHED_FIFO real-time threads, with a crash-restarting supervisor and a `/dev/pdm` resource manager. Measured in QEMU: worker back in ~1.3 ms after `kill -9`, and wake-up max 17 µs vs 12.1 ms without real-time priority under CPU load. See [qnx/README.md](qnx/README.md).

## Key Measured Results

Every number below was measured on the target hardware (`ESP32-D0WD-V3 @ 240 MHz` + MPU6500 `WHO_AM_I=0x70`) or on the host against recorded datasets. Full per-phase test logs, dataset breakdowns, and ablation tables are in [docs/RESULTS.md](docs/RESULTS.md); hardware/ML debugging stories are in [docs/LESSONS.md](docs/LESSONS.md).

| Metric | Measured result | Scope & caveats |
|---|---|---|
| Sampling rate, jitter & drops (real MPU, `INT` data-ready) | **999.2 Hz**, period **999..1010 us**, jitter **~10 us**, **0** duplicates, **0** overruns / drops / discarded windows | **Hardware-tested** (at rest, 40 s). Free-running `esp_timer` gave **~28/s (2.8 %)** duplicates and **~196 us** jitter; mock mode (`esp_timer`, 22 s) gave **1000.0 Hz**, **190 us** jitter, **85/85** CRC-valid windows. |
| Feature extraction latency (`features_compute`, 59 `float32` features) | min **890** / avg **953** / max **1224 us** (**0.4 %** of 256 ms window), **137/137** analysed (**0** skipped) | **Hardware-tested** (100 live windows, raw DATA streaming on). Boot self-test vs Python: **PASS 590/590** (worst at **1.9 %** of `1e-3 rel + 1e-5 abs` tolerance). |
| Inference latency (`ori_indep`, 17 features) | `int8` NN: **avg 404 us** (312–1064 us, self-test) / **avg 885 us** (779–1107 us, live with raw DATA on)<br>Decision tree: **avg 9 us** (2–54 us, self-test) | **Hardware-tested**. Live NN figure includes preemption by the priority-5 `window` task printing 5 KB DATA lines (measured before the idle filter; raw-off not measured separately). Boot self-test vs Python: **30/30** exact raw `int8`, **10/10** class match. |
| Memory footprint (flash & RAM) | Full firmware with Wi-Fi + MQTT: app binary **1,066 KB** (**31 %** of the 1.5 MB app partition free); static DRAM **68.3 KB** (**38 %**), IRAM **76 %**; free heap after init **~128 KB**. `.tflite` **3,632 B**; TFLM arena **1,100 B** used / **2,048 B** reserved | `idf.py size` + boot log / `metrics` topic. Before the uplink (Phase 3B) the app was **368 KB** with **221 KB** free heap, so Wi-Fi/lwIP/MQTT/TLS account for most of the size. TFLM adds **33 KB** code; **~30 KB** is optional boot self-test reference data (disable in menuconfig). Decision tree: **13 nodes**, no arena. |
| Held-out cross-session accuracy (LOSO, 4 rig rebuilds) | `ori_indep` `int8` NN: **74.7 %** mean (**59.8 %–99.3 %** across `day1`–`day4`)<br>Decision tree: **69.4 %** mean (**37.9 %–94.0 %**) | **Host-tested** on 1,744 running windows (`day1`–`day4`, after dropping 56 stopped windows `< 2.5` `ori_total_power_log10`). Per-session spread (**60–99 %**) matters more than the mean; `imbalance` vs `loose` and residual 1X in `normal` across rebuilds remain open. |
| Live classification (`live2`, replacement motor + rebuild) | `int8` NN: **92.2 %** (`166/180`)<br>Decision tree: **89.4 %** (`161/180`) | **Hardware-tested** (60 windows/class). Includes 10 `idle` motor-stall windows counted as wrong (NN excluding stalls: `166/170` = **97.6 %**). **Caveat:** one good held-out session, not a guarantee given the 60–99 % LOSO spread. Motor off: **95/95** `idle`, **0** false alarms. |
| MQTT reconnect & offline event buffering (router-off ~3 min) | AP -> IP **2.4 s** -> MQTT **5.3 s** -> ring flushed **0.2 s** later (**~7.9 s** total, plus up to **30 s** Wi-Fi backoff); LWT `offline` at **16 s**; **5/5** offline events delivered (`"buffered":true`) | **Hardware-tested** (15 s keepalive). Re-test after `INT_STATUS` & spin-up fixes: **6.6 s** reconnect, flush **0.14 s** later, **2/2** offline events delivered, **0** false alarms. |
| Wi-Fi on vs. off sampling impact (same boot, real MPU) | Wi-Fi on (45 s): **4** overruns, **0** dropped, **7–12 us** jitter<br>Wi-Fi off (65 s): **8** overruns, **0** dropped, **7–17 us** jitter | **Hardware-tested**. Down from **~595** dropped samples per Wi-Fi connect when `window` ran on core 0. Residual 4-sample overrun bursts (~1/min, **~0.01 %** of samples) occur with Wi-Fi on or off (cause unknown). |

| Live test confusion matrices (`live2`, 180 windows) | LOSO held-out accuracy across 4 rebuilds |
|---|---|
| ![Live confusion matrices](docs/figures/live2_confusion_matrices.png) | ![LOSO per-session accuracy](docs/figures/loso_per_session_accuracy.png) |

---

## Quick Start

### 1. Clone and configure

Open an **ESP-IDF v5.5 PowerShell / CMD** terminal:

```powershell
git clone <repo-url>
cd tinyml-predictive-maintenance-node
idf.py set-target esp32
idf.py menuconfig
```

In `idf.py menuconfig` -> **TinyML PdM Node**:
- **Hardware vs. mock:** **Use mock sensor** is `y` by default so the full pipeline runs without wiring an MPU6050. Uncheck it once the sensor is wired.
- **Wi-Fi & MQTT (`Wi-Fi and MQTT uplink`):** set `Wi-Fi SSID`, `Wi-Fi password`, and `MQTT broker URI` (default `mqtt://broker.hivemq.com` is a **public** test broker; use a private broker for anything beyond testing). Credentials live only in `sdkconfig` (git-ignored, never in `sdkconfig.defaults`).

### 2. Build, flash, and note the node ID

```powershell
idf.py build
idf.py -p COMx flash monitor    # your serial port (COM3 here); Ctrl+] exits
```

Check the boot log for:
- Real sensor: `WHO_AM_I = 0x68` (or `0x70` for MPU6500 clones) and `Configured and verified`.
- Boot parity checks: `features_selftest` (`590/590`) and `inference_selftest` (`10/10`).
- MQTT node ID: `uplink: starting: node id <12-hex-mac>, ... topics pdm/<id>/{status,event,metrics}`.

Runtime console commands (at `921600` baud): `help`, `status`, `uplink`, `wifi on|off`, `label normal|imbalance|loose`.

### 3. Run a live dashboard (or offline replay)

#### Option A: Browser web dashboard (`dashboard/web/`, tested with replay and with the live node)

No build step or `npm` needed — open [`dashboard/web/index.html`](dashboard/web/index.html) in Chrome/Edge or serve it locally:

```powershell
python -m http.server 8000 -d dashboard/web
```

Open `http://localhost:8000/?id=<12-hex-mac>&broker=ws://broker.hivemq.com:8000/mqtt` for live MQTT over WebSockets (subscribes only to `pdm/<id>/#`), switch between 4 themes (*Industrial dark*, *Glass*, *Clean light*, *Blueprint*), record live `.jsonl` sessions, or click **Replay** and load `data/live/results_live2.csv` offline. See [dashboard/web/README.md](dashboard/web/README.md).

#### Option B: Python desktop dashboard (`dashboard/dashboard.py`)

Install dashboard dependencies (Python 3.10+):

```powershell
pip install paho-mqtt matplotlib
```

*(For full ML retraining in `ml/`, see [ml/README.md](ml/README.md) — TensorFlow 2.22 uses Python 3.12 in `ml/.venv`.)*

**Live MQTT mode** (subscribes strictly to `pdm/<id>/#`, never `#`):

```powershell
python dashboard/dashboard.py --broker broker.hivemq.com --id <12-hex-mac>
```

**Offline replay mode (no hardware or broker required):**

```powershell
python dashboard/dashboard.py --replay data/live/results_live2.csv --speed 2
```

### Hardware wiring (when `CONFIG_PROJECT_USE_MOCK_SENSOR=n`)

| MPU6050 / MPU6500 | ESP32 DevKit | Note |
|---|---|---|
| VCC | 3V3 | Not 5 V |
| GND | GND | |
| SDA | GPIO21 | Configurable in menuconfig |
| SCL | GPIO22 | Configurable in menuconfig |
| AD0 | GND | Address `0x68` (`0x69` if tied to 3V3) |
| INT | GPIO4 | Data-ready interrupt (sampling clock) |

Mount the MPU rigidly on the base **3–5 cm from the motor** (not on the motor body, where brush noise froze the I2C interface), power the motor from a separate 5 V USB supply, and route I2C/INT wires away from the motor leads. Full protocol in [docs/DATA_PROTOCOL.md](docs/DATA_PROTOCOL.md).

---

## Design Trade-offs

- **`esp_timer` vs. hardware data-ready (`INT` + `INT_STATUS`):** A free-running 1 kHz ESP32 timer drifted against the sensor's `999.2 Hz` internal clock and produced **~28/s (2.8 %)** duplicate reads and **~196 us** jitter. Sampling on the sensor's `INT` pin reduced duplicates to **0** and jitter to **~10 us** (`esp_timer` is kept for mock mode and as `CONFIG_PROJECT_SAMPLING_DRDY=n` fallback). Because motor EMI also injected fake pulses on `INT`, the driver reads `INT_STATUS` (`0x3A`) in the same 7-byte I2C burst as the accel data and skips pulses without a new-sample flag.
- **`int8` Neural Network vs. Decision Tree:** Both models run on every window (`CONFIG_PROJECT_COMPARE_MODELS=y`) for apples-to-apples comparison on a motor whose speed drifts. The `int8` NN (`17 -> 16 -> 8 -> 3`, `3,632 B`) beats the depth-3 tree on mean LOSO accuracy (**74.7 %** vs **69.4 %**) and stability across rebuilds (`59.8–99.3 %` vs `37.9–94.0 %`) at modest cost (`~0.40 ms` vs `~9 us`, `1,100 B` tensor arena).
- **On-device events/metrics over MQTT vs. streaming raw waveforms:** Raw 1 kHz 3-axis windows require ~20 KB/s over UART (`DATA,2,...` with CRC32 for offline dataset collection). In production (`PROJECT_STREAM_RAW=n`), MQTT carries only retained state (`status`), debounced fault/cleared alarms (`event`, QoS 1 with a 16-event offline ring buffer), and 60 s health/timing telemetry (`metrics`).
- **Core 1 (acquisition + ML) vs. Core 0 (Wi-Fi/MQTT/console):** Originally `window` sat on core 0; WPA2 key derivation (~0.6 s in the priority-23 Wi-Fi task) starved it and dropped **~595 samples per Wi-Fi connect**. Moving `window` (prio 5) and `dsp` (prio 4) onto core 1 next to `sampler` (prio 22) eliminated drops; replacing character-by-character `newlib` `stdout` writes with one `uart_write_bytes()` call per line eliminated the resulting core-1 UART overruns.

---

## Known Limitations

1. **~~Unsynchronised clocks~~ (resolved 2026-12-04):** Resolved by data-ready `INT` sampling (**0** duplicates, **~10 us** jitter); timer mode remains available (`CONFIG_PROJECT_SAMPLING_DRDY=n`, **2.8 %** duplicates).
2. **Timestamp = interrupt time + filter delay:** `esp_timer_get_time()` is captured in the GPIO ISR, while the 184 Hz DLPF adds a fixed ~2 ms group delay (harmless for spectral features). The first ~5 pulses at boot arrive before the ISR attaches (`overruns=5` before window 0).
3. **The mock is a model, not a measurement:** Real fan signatures differ; train and evaluate only on `source=mpu6050` recordings.
4. **Recovery accounting:** When `sensor_recover()` succeeds in timer mode, slots during the ~150 ms blocking recovery are counted as `overruns`, not `down_slots`.
5. **UART back-pressure in timer mode:** When `esp_timer` dispatches on core 0 alongside UART output, slow baud rates (115200) or heavy printing add timer jitter (~190 us at 921600 baud).
6. **Undetected I2C wire corruption:** Failed I2C transfers are caught and recovered, but a corrupted transfer that still ACKs passes through (the USB CRC32 only protects ESP32-to-PC).
7. **Recovery cannot un-freeze a locked-up sensor:** An I2C bus reset cannot recover an MPU whose internal state froze from motor EMI; only a power cycle restores it.
8. **Open: motor EMI reaching the I2C bus:** In router-off run 2 on the replacement motor, motor noise caused **62** I2C read errors (one 2.2 s dropout, auto-recovered), **~250** duplicate reads, **140–300 us** jitter (bursts to **~950 us**; **6 us** motor off), and **~28 %** discarded windows (`day1`–`day4` were unaffected). Electrical fix needed: a 0.1 uF capacitor across the motor terminals and shorter/shielded I2C routing.
9. **Open: residual 4-sample overrun bursts (~1/min):** Over 12 min, **93** overruns (~0.01 % of samples) occurred in bursts of 4 missed samples about once a minute, identically with Wi-Fi on or off; root cause not yet identified.
10. **Cross-session `imbalance` vs. `loose` / residual 1X generalisation:** With 4 recorded sessions, LOSO `int8` NN accuracy spans **59.8 %–99.3 %** (`day3` normal had residual blade imbalance and was predicted `imbalance`; `day2` imbalance mostly predicted `loose`).

---

## Project Layout & Documentation

```
main/                  app_main.c (console + startup), Kconfig.projbuild
components/sensor/     sensor.h common API, mpu6050.c (real + INT_STATUS), mock_sensor.c
components/pipeline/   data-ready sampler, gap-free windowing, DATA v2 + CRC32, dsp task, stats
components/features/   C port of ml/features.py (esp-dsp FFT) + boot self-test
components/inference/  TFLite Micro int8 NN + decision tree, idle gate, health EMA, events
components/uplink/     Wi-Fi + MQTT client, retained status/LWT, 16-event offline ring, metrics
dashboard/             Python live/replay MQTT dashboard (dashboard.py) + 4-theme web UI (dashboard/web/)
qnx/                   QNX 8.0 gateway: real-time engine, supervisor + /dev/pdm resmgr, MQTT client (qnx/README.md)
ml/                    Feature extraction, LOSO ablation, int8 TFLite & tree export (ml/README.md)
tools/                 replay_raw.py, record_session.py, log_to_csv.py, live_eval.py, inspect_data.py, plot_results.py
docs/                  RESULTS.md, LESSONS.md, DATA_PROTOCOL.md, AUDIT.md, architecture.svg, figures/
```

- [docs/RESULTS.md](docs/RESULTS.md) — Complete Phase 1–3 hardware results, datasets (`day1`–`day4`), and ML ablations.
- [docs/REFERENCE.md](docs/REFERENCE.md) — Sensor configuration, mock vs real, sampling design table, DATA line format, and how to record a dataset.
- [docs/LESSONS.md](docs/LESSONS.md) — Six hardware/ML pitfalls diagnosed by measurement.
- [docs/DATA_PROTOCOL.md](docs/DATA_PROTOCOL.md) — Rig setup, fault construction, and multi-session recording protocol.
- [docs/AUDIT.md](docs/AUDIT.md) — Week 1 acquisition code audit.
- [ml/README.md](ml/README.md) — Host training, LOSO evaluation, and C header export commands.

## Future Work

- **Electrical EMI suppression:** Add a 0.1 uF ceramic capacitor across the motor terminals (plus optional ferrite/shielding on I2C/INT) and power the MPU via a GPIO or MOSFET so firmware can power-cycle a locked-up sensor automatically.
- **More rigs & RPM normalisation:** Record across additional motors/mounts and normalise harmonic bins relative to tracked shaft speed to close the `imbalance` vs. `loose` gap across rebuilds.
- **Locate the ~1/min 4-sample overrun source** (flash/NVS or background IDF timer) and re-measure live NN latency with `CONFIG_PROJECT_STREAM_RAW=n`.

## Roadmap

- [x] Week 1: sensor driver with fault recovery, 1 kHz FreeRTOS sampling, mock mode, validated CSV logger
- [x] Week 2: dataset (3 classes x 4 sessions, 1,800 windows), orientation-independent features, LOSO ablation, int8 TFLite export
- [x] Week 3: on-device features + inference (live test 92.2 % NN / 89.4 % tree on one rebuild), Wi-Fi + MQTT uplink (router-off test: 5/5 buffered events delivered)
- [ ] Week 4: live/replay MQTT dashboard, architecture diagram, confusion/LOSO figures, lessons & final documentation (done); demo video (pending)
