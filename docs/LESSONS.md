# Engineering Lessons (Diagnosed by Measurement)

Every non-obvious design change in this project came from measuring on hardware or evaluating against independent rebuilds, never from guessing.

## 1. Free-running timer vs. data-ready interrupt (2.8 % duplicates → 0)

- **Symptom:** With a 1 kHz `esp_timer` driving I2C reads of the real MPU6500, `mpu6050.c` recorded **~28 duplicate reads per second (2.8 %)** and **~196 us** period jitter (`803..1192 us`).
- **Root cause:** The sensor's internal clock actually runs at **999.2 Hz**, and the ESP32 timer's ~190 us dispatch wobble on core 0 caused reads to occasionally land just before the sensor updated its accel registers.
- **Fix:** Switched sampling to the sensor's hardware data-ready pulse (`INT -> GPIO4` ISR on core 1), capturing `esp_timer_get_time()` inside the ISR (`pipeline.c`).
- **Measured result:** Duplicate reads dropped from **~28/s (2.8 %) to 0**, sample period tightened to **999..1010 us**, and jitter dropped from **~196 us to ~10 us**.
- **Follow-on lesson (INT-wire recovery):** Unplugging only the `INT` wire left I2C working, so checking I2C during recovery caused the node to flap offline/online ~6x/s and over-count a 4.5 s outage as 64,233 missing samples. Recovery now waits for a real data-ready pulse before resuming.

## 2. Brushed-motor EMI locking up the MPU6050 (sensor moved to the base)

- **Symptom:** With the MPU taped directly onto the brushed DC motor body, the sensor stopped answering on I2C as soon as the motor started, and stayed frozen even after the motor was turned off.
- **Diagnosis:** Turning the motor off without touching any wires produced no recovery, whereas replugging USB without touching wires brought the sensor back — proving an electrical chip lock-up rather than a loose jumper. (An I2C bus reset cannot clear a locked-up MPU; only power cycling does.)
- **Fix:** Moved the MPU to the rigid box lid **3–5 cm away** from the motor, with I2C/INT wires routed away from the separate 5 V motor supply leads (`docs/DATA_PROTOCOL.md`).
- **Measured result:** **0 freezes** during normal test runs, while the 1X vibration peak remained **300–900 mg** (~40x the noise floor). *(Note: motor EMI reaching the I2C bus on a replacement motor later caused 62 I2C read errors and ~28 % discarded windows in a run — an electrical issue best addressed with a 0.1 uF motor capacitor and shorter/shielded routing.)*

## 3. Shortcut learning across rebuilds (98.7 % CV vs. 65.1 % held-out)

- **Symptom:** Models trained on `day1` (450 windows) achieved **97.6 %–98.7 %** 5-fold CV accuracy, yet collapsed to **65.1 %** (`int8` NN) and **65.8 %** (Decision Tree) on `day2`, predicting **0 %** recall on `imbalance` (`142–150` of `150` predicted as `normal`).
- **Diagnosis:** Comparing feature means between `day1` and `day2` showed two shortcuts:
  1. **Axis orientation:** Re-taping the motor and sensor shifted `imbalance` 1X energy from `az_band_1` (`7862.9` on `day1` → `649.3` on `day2`) into `ay_band_1` (`5424.2`) and `az_band_2` (`2727.4`).
  2. **Speed drift / heavy weights:** Early tests showed a heavy imbalance weight dragged rotation from ~102 Hz down to ~47 Hz, and motor warm-up shifted speed from ~102 Hz cold to ~86 Hz warm.
- **Fix:**
  1. Recorded 4 independent rig rebuilds (`day1`–`day4`, 1,800 windows) using rotating class blocks (`tools/record_session.py --rounds`) after a 3-min warm-up (`docs/DATA_PROTOCOL.md`), evaluated strictly with **Leave-One-Session-Out (LOSO)** CV.
  2. Built 17 orientation-independent features (`ori_indep` in `ml/features.py`) from the 3-axis summed spectrum `P[k] = |X_x[k]|^2 + |X_y[k]|^2 + |X_z[k]|^2` and dropped `dom_freq_hz`.
- **Measured result:** Mean LOSO `int8` NN accuracy rose from **67.0 %** (`per_axis`, 39 features) to **74.7 %** (`ori_indep`, 17 features, 3,632 B `.tflite`), varying **59.8 %–99.3 %** per rebuild.

## 4. "Silence = loose" from stopped windows in training data (idle gate)

- **Symptom:** On the ESP32 with the motor switched off, the deployed model continuously reported `"loose"`.
- **Diagnosis:** Inspecting the 1,800 recorded windows revealed **56 windows (3 %)** where the motor had briefly stopped or stalled during recording (`day1` loose 29, `day2` loose 17, `day1` normal 8, `day3` imbalance 2). Because most silent windows were labelled `"loose"`, the classifier learned `"silence = loose"`.
- **Fix:** Added an idle power gate (`ori_total_power_log10 < 2.5`, exported from Python to `ml/out/norm_params.h` so training and firmware cannot drift apart). Motor-off windows measured `-0.33..1.79` while every running window measured `2.87+`. Training excludes idle windows (leaving 1,744 windows); firmware reports them as `idle` without moving the health score or raising fault events. Spin-up windows (first 8 windows / ~2 s after `idle -> running`) are also ignored for health/events, and `idle` resets the debounce streak (`pipeline.c`).
- **Measured result:** Motor-off test produced **95/95** `idle` windows and **0** false fault alarms; spin-up starts in run 2 of the router-off test also produced **0** false alarms.

## 5. Wi-Fi starving the window task + per-character UART writes (core split)

- **Symptom:** With Wi-Fi enabled and the `window` task on core 0 (the original plan reserved core 1 for the sampler and expected core 0 to absorb Wi-Fi), every Wi-Fi connection attempt dropped **~595 samples** at the queue (**1,188** dropped in the first 10 s). After moving `window` and `dsp` to core 1, drops went to **0**, but sampler overruns jumped by **+3/s**.
- **Diagnosis:**
  1. WPA2 key derivation runs in the priority-23 Wi-Fi task on core 0 for ~0.6 s of continuous CPU, starving the lower-priority `window` task whenever both share core 0.
  2. Once `window` moved to core 1, `newlib` `stdout` through VFS called `uart_write_bytes()` **once per character** (~15,000 lock operations for a single 5 KB `DATA` line), delaying the sampler on core 1. *(Earlier in Week 1, we also caught ESP-IDF 5.x silently staying at 115200 baud instead of 921600 without `CONFIG_ESP_CONSOLE_UART_CUSTOM=y`, which choked the ~20 KB/s raw stream.)*
- **Fix:** Pinned `sampler` (prio 22), `window` (prio 5), and `dsp` (prio 4) to **core 1**, kept Wi-Fi / lwIP / MQTT / `uplink` (prio 3) / `console` (prio 2) on **core 0**, and switched line output (`console_write()` in `pipeline.c`) to **one `uart_write_bytes()` call per line** under `flockfile(stdout)`.
- **Measured result:** Dropped samples fell from **~595 per connect to 0**; queue peak dropped from **130 to 16** samples; Wi-Fi on (45 s: 4 overruns, 0 dropped, 7–12 us jitter) vs Wi-Fi off (65 s: 8 overruns, 0 dropped, 7–17 us jitter) showed no measurable impact from Wi-Fi.

## 6. Fake data-ready pulses from motor noise (`INT_STATUS` check)

- **Symptom:** During run 1 of the router-off rig test with the motor running, electrical noise on the `INT` wire triggered extra GPIO4 edges, inflating the measured tick rate to **1,007–1,017 Hz** with periods down to **0–30 us** and fake overruns.
- **Diagnosis:** The `INT` wire is susceptible to motor EMI, causing the GPIO ISR to wake `sampler_task` when the MPU6500 had not actually produced a new sample.
- **Fix:** Read `REG_INT_STATUS` (`0x3A`, which sits directly before `ACCEL_XOUT_H` `0x3B`) as a **7-byte burst** instead of 6 bytes (`mpu6050.c`). If bit 0 ("new data ready") is 0, `mpu6050_read_accel()` returns `ESP_ERR_NOT_FINISHED` and increments `spur` (`spurious`). Missed samples (`overruns`) are computed from elapsed time `now_us - last_us` instead of the ISR notification count.
- **Measured result:** In run 2 with the motor running, **~1,450 noise pulses (~15/s)** were rejected, restoring the measured tick rate to **999.3 Hz**. This fixed the clock, not the noise: with the motor on, overruns still rose (57 -> 292), with 62 I2C read errors and ~28 % of windows discarded, because the noise also reaches the I2C bus (open; README limitation 8).
