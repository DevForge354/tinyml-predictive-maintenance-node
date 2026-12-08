# Measured Results (Phases 1–3)

All hardware tests, dataset sessions, and host ML evaluations from Phases 1–3. Every number here was measured on hardware (`ESP32-D0WD-V3 @ 240 MHz` + MPU6500/MPU6050) or on the host against recorded CSVs; nothing is estimated or rounded up.

## Test status

| What | Status |
|---|---|
| Builds: mock and real MPU6050 configurations | **passed** (ESP-IDF 5.5.6, no warnings) |
| CRC32: firmware algorithm vs Python `zlib.crc32` | **passed** (host-compiled test) |
| Mock classes are spectrally distinct | **passed** (host-compiled, FFT checked) |
| Logger validation (CRC, label, source, gaps) | **passed** (replay test) |
| Sample rate, jitter, drops on a real ESP32 (mock sensor) | **hardware-tested**, see below |
| Runtime `status` / `label` commands | **hardware-tested** (label switch also switches mock mode) |
| MPU6050 init, recovery after unplugging | **hardware-tested**, see below |
| Classes distinguishable on the real motor | **hardware-tested** (short test, 55 windows per class), see below |
| C features equal Python features (all 59, 10 real windows) | **hardware-tested** (self-test on the ESP32 at boot), see below |
| Feature extraction time and effect on sampling | **hardware-tested**, see below |
| NN and tree on the ESP32 equal Python/sklearn (10 real windows, raw int8 outputs too) | **hardware-tested** (self-test at boot), see below |
| Motor off is reported as `idle`, no false fault events | **hardware-tested** (95/95 windows idle) |
| Live classification of the 3 conditions on the fan | **hardware-tested**: NN 92.2 %, tree 89.4 % on a new motor and rebuild (one session, 60 windows per class), see below |
| Wi-Fi + MQTT uplink, router-off buffering, Wi-Fi on/off impact | **hardware-tested**, see below |

## Hardware result: mock sensor, ESP32-D0WD-V3 @ 240 MHz (2026-12-03)

22 s capture, raw DATA streaming on, 921600 baud:

| Metric | Measured |
|---|---|
| Timer rate / read rate | 1000.0 Hz / 1000.0 Hz |
| Sample period (min..max) | 810..1190 us (jitter 190 us) |
| Overruns / dropped / discarded windows | 0 / 0 / 0 |
| Valid windows (CRC-checked on PC) | 85 of 85 complete lines, no sequence gaps |
| Queue peak | 141 / 512 |
| Free stack: sampler / window / console | 3496 / 1744 / 1908 bytes |

Bug found on hardware: the console was silently at **115200** baud because ESP-IDF 5.x ignores `CONFIG_ESP_CONSOLE_UART_BAUDRATE` unless `CONFIG_ESP_CONSOLE_UART_CUSTOM=y`. At 115200 the UART could not carry the ~20 KB/s raw stream: the read rate fell to 962 Hz, with 38 missed samples/s, period 16..2366 us, and about half of all windows discarded (the gap detection caught every one). Fixed in `sdkconfig.defaults`.

## Hardware result: real sensor at rest on a table (2026-12-03)

The board sold as "MPU6050" reports `WHO_AM_I = 0x70`, i.e. an **MPU6500** (common on GY-521 clones). Its accel registers are compatible, so it passes the allow-list.

| Metric | Measured |
|---|---|
| Rate / overruns / read errors | 1000.0 Hz / 0 / 0 (40 s) |
| Mean at rest (x, y, z) | -0.071, +0.052, +1.036 g (uncalibrated offset + tilt) |
| Noise (std) per axis | 4.4 / 4.4 / 5.9 mg, consistent with the MPU6500 datasheet |
| **Duplicate reads** | **~28/s (2.8 %)**: the sensor clock is slower than the 1 kHz ESP32 timer (Known limitation 1) |
| Lines failing CRC on the PC | about 1 in 150 (USB-UART at 921600), rejected by the logger |

**Recovery test** (SDA pulled for about 6 s while running): detected after 20 failed reads (20 ms), retried once per second, recovered within 1 s of reconnecting, back to 1000 Hz with no reset. Missing samples were fully accounted for (6106 offline + 125 overrun during the blocking recovery + 20 failed reads), and only the one interrupted window was discarded.

## Hardware result: data-ready sampling (INT -> GPIO4), at rest (2026-12-04)

| Metric | Free-running timer | **Data-ready interrupt** |
|---|---|---|
| Duplicate reads | ~28/s (2.8 %) | **0** |
| Sample period (min..max) | 803..1192 us | **999..1010 us** |
| Jitter (vs measured mean) | ~196 us | **~10 us** |
| Measured rate | 1000 Hz (ESP32 timer) | **999.2 Hz** (sensor clock) |
| Overruns / drops / discarded windows (steady state, 40 s) | 0 / 0 / 0 | 0 / 0 / 0 |

**INT-wire pull test** (INT unplugged for about 5 s while running): detected after 20 ms. Recovery was retried once per second. Each attempt found the sensor alive on I2C but without pulses, and the log said so. It came back online within 1 s of reconnecting, with 5268 missing samples counted (matching the 5.25 s outage) and 1 window discarded. Two bugs were found and fixed by this test: the node flapped offline/online about 6x/s because recovery checked I2C but not the pulses, and each flap re-counted the outage (64233 "missing" samples for a 4.5 s outage).

## Hardware result: the three classes on the real motor (2026-12-05)

Rig: small brushed DC motor with a 4-blade propeller, taped to a box lid, powered from a separate 5 V USB charger. MPU on the lid 3-5 cm from the motor (see [DATA_PROTOCOL.md](DATA_PROTOCOL.md)). 15 s per condition, 55-56 CRC-valid windows each, 0 clipping, at most 1 I2C error per run.

| Feature | Motor off | normal | imbalance | loose |
|---|---|---|---|---|
| RMS, z | 8 mg | 460 mg | 935 mg | 430 mg |
| 1X peak (rotation), z | – | 876 mg @ 86 Hz | **1969 mg** @ 74 Hz | 556 mg @ 102 Hz |
| 2X / 1X, y | – | 0.21 | 0.54 | **1.04** |
| Energy above 150 Hz, y | – | 9 % | 48 % | **71 %** |
| Kurtosis, y | – | 1.66 | 1.99 | **3.17** |

The signatures match vibration theory: imbalance raises the once-per-revolution (1X) peak, looseness adds harmonics and impacts. This is a short check, not the dataset.

Three problems found while setting up the rig:
1. **Motor noise froze the sensor.** With the MPU taped on the motor, it stopped answering on I2C as soon as the motor ran, and stayed frozen after the motor stopped, until a power cycle. Diagnosis: motor off with nothing touched gave no recovery; a USB replug with no wire touched recovered it, so it was a lock-up, not a loose wire. Fix: the sensor moved to the base 3-5 cm away, with its wires routed away from the motor wires. After that, 0 freezes with the motor running.
2. **A heavy imbalance weight changed the speed, not just the balance.** It clipped the sensor at +-4 g (`sat=174` in 10 s) and dragged the motor from ~102 to ~47 Hz. A model would learn "slow = imbalance". A small weight halfway along a blade keeps `sat=0` and doubles the 1X peak.
3. **The motor speed drifts** (~102 Hz cold, ~86 Hz warm), so the classes are recorded in rotating blocks after a warm-up (`record_session.py --rounds`).

## Dataset: session day1 (2026-12-06)

Recorded with a replacement motor of the same type (the first one burned out after the heavy-weight stall). 150 windows per class, all 450 gap-free, 2 clipped samples in total.

![day1 average spectra](figures/day1_fft_overlay.png)

| | normal | imbalance | loose |
|---|---|---|---|
| Rotation speed (1X) | ~98 Hz | ~82 Hz | ~86 Hz |
| 1X peak, y | 0.08 g | **0.68 g** | 0.18 g |
| Signature | low, broad 1X | sharp 1X plus harmonics (164, 246, 328 Hz) | **0.5X (~43 Hz), 1.5X (~129 Hz), 2X (~172 Hz)**, broadband, kurtosis 4.0 vs 2.0 |

Looseness showing half-order components (0.5X, 1.5X) is the textbook signature. Caveat: the speed differs by class (normal ran ~16 % faster), so a model could partly use speed. The held-out day2 session will show whether it generalises.

## Dataset: session day2, held-out test set (2026-12-06)

Recorded the same day as day1, ~25 min later, after a full rebuild (motor and MPU re-taped, weight re-applied, looseness created differently). 150 windows per class, all gap-free, 0 clipped samples.

![day2 average spectra](figures/day2_fft_overlay.png)

| Feature | normal d1 / d2 | imbalance d1 / d2 | loose d1 / d2 |
|---|---|---|---|
| Rotation speed | 98 / 98 Hz | 82 / 82 Hz | 86 / **66 Hz** |
| 1X peak, y | 84 / 294 mg | **676 / 761 mg** | 176 / 76 mg |
| Kurtosis, y | 2.01 / 1.48 | 2.08 / 1.65 | **3.99 / 3.72** |

What carries over between sessions: imbalance = a dominant 1X with harmonics; loose = impacts (kurtosis ~4) and broadband energy. What does not: the normal baseline's level (3.5x higher after re-taping) and the loose rotation speed (86 -> 66 Hz). Since speed alone would misclassify day2 loose, day2 is a meaningful test of whether a model learned the fault or the speed.

Recording problems during day1: the sensor froze once more with the motor running (power cycle needed), and one partial run was recorded with the motor not spinning. Both were caught by checking the data before accepting it and moved to `data/raw/rejected/`; the session was finished with `record_session.py --classes`.

## Dataset: sessions day3 and day4 (2026-12-07)

Both recorded on 2026-12-07, a different day from day1/day2, each after a full rebuild with a deliberate change: day3 had the weight nearer the tip on a different blade and the loose mount shimmed at the other end; day4 had the weight nearer the centre, the normal mount taped slightly looser, and looseness made by peeling a different tape strip. 150 gap-free windows per class each, 0 clipped samples (except 12 of 115,200 in day3 imbalance). The four sessions together: 1,800 windows.

![day3 average spectra](figures/day3_fft_overlay.png)
![day4 average spectra](figures/day4_fft_overlay.png)

| Feature | normal d3 / d4 | imbalance d3 / d4 | loose d3 / d4 |
|---|---|---|---|
| Rotation speed | 98 / 98 Hz | 86 / 74 Hz | 70 / **47 Hz** |
| 1X peak, y | **712** / 214 mg | 353 / 807 mg | 134 / 329 mg |
| Kurtosis, y | 1.51 / 1.48 | 2.32 / 2.03 | 2.74 / 1.99 |
| Energy > 150 Hz (all axes) | 1 % / 19 % | 52 % / 23 % | 46 % / 43 % |

What this adds: in day3 the propeller apparently went back on slightly off-centre, so "normal" had a strong 1X of its own (higher on y than day3 imbalance), as real machines with residual imbalance do. In day4 the motor slowed during the session (imbalance 74 -> 66 Hz, loose 55 -> 43 Hz). Speed and single-axis 1X therefore cannot separate the classes across sessions; broadband energy and total vibration level are more consistent.

Recording problems during day4: the motor stalled, restarted and stopped after 60 imbalance windows. The partial file was moved to `data/raw/rejected/` and imbalance + loose were re-recorded with `--classes`.

## Phase 2B: single-session baseline — feature extraction & held-out day2 evaluation (host-tested, 2026-12-06)

Trained strictly on `day1` (450 windows; hyperparameters selected by 5-fold CV on `day1` only) and evaluated on the held-out rebuilt `day2` session (450 windows), using `ml/features.py` (42 `float32` features: 5 time-domain + 8 FFT energy bands + `dom_freq_hz` per axis). Full setup and commands in [ml/README.md](../ml/README.md).

| Model (held-out `day2`, single-session baseline) | With `dom_freq` (42) | Without `dom_freq` (39) |
|---|---|---|
| Model A: Decision Tree (`max_depth=3`) | 65.7778% | 65.7778% |
| Model B: Keras Dense (`input -> 16 -> 8 -> 3`, float32) | 65.1111% | 64.8889% |
| Model B: TFLite full-integer `int8` | 65.1111% (4032 B) | 65.1111% (3984 B) |

- **Ablation conclusion (single-session baseline):** removing `dom_freq_hz` did not reduce held-out `int8` NN accuracy (`65.1111%` vs `65.1111%`), avoiding reliance on rotation speed.
- **Cross-session diagnosis:** both models achieved `97.6%–98.7%` 5-fold CV on `day1`, and on `day2` achieved `100%` recall on `normal` and `94.7%–97.3%` recall on `loose`, but `0%` recall on `imbalance` (`142–150` of `150` predicted as `normal`). Inspecting feature means explains why: on `day1`, `imbalance` showed strongly on `az_band_1` (7862.9 vs 1280.0 normal), whereas after re-taping the motor and sensor for `day2`, `az_band_1` for `imbalance` dropped to 649.3 while `ay_band_1` rose to 5424.2 and `az_band_2` to 2727.4. Models trained on a single mounting orientation relied on `az` and did not generalise across a re-mount.

## Phase 2B.2: orientation-independent features & leave-one-session-out evaluation (host-tested, 2026-12-07)

Evaluated across all four discovered sessions (`day1`–`day4`, 1,800 windows total) using **leave-one-session-out (LOSO)**: each fold trains on 3 sessions (hyperparameters chosen by session-grouped CV inside those 3 training sessions only; standardiser and int8 calibration fit on training sessions only) and tests on the held-out 4th session. `ml/features.py` keeps the 42 per-axis features and adds 17 orientation-independent features computed from the summed spectrum `P[k] = |X_x[k]|^2 + |X_y[k]|^2 + |X_z[k]|^2` (`total_power_log10`, 8 band shares, harmonic shares at `0.5x/1x/1.5x/2x/3x f0` where `f0` is the peak in `50–120 Hz`, `broadband_share`, `max_kurtosis`, `max_crest`).

**Idle filter (added in Phase 3B):** testing on the ESP32 with the motor switched off showed the model reporting "loose". The cause was in the data: 56 of the 1,800 windows (3 %) were recorded while the motor had stopped or stalled (day1 loose 29, day2 loose 17, day1 normal 8, day3 imbalance 2), so the model had learned "silence = loose". Windows with `ori_total_power_log10 < 2.5` are now excluded from training (motor off measures -0.33..1.79; every running window 2.87 and up), and the firmware reports them as `idle` instead of classifying them. Results below are on the 1,744 remaining windows.

![LOSO per-session accuracy](figures/loso_per_session_accuracy.png)

| Feature set (features) | Model | `day1` | `day2` | `day3` | `day4` | Mean LOSO |
|---|---|---:|---:|---:|---:|---:|
| `per_axis` (39) | Decision Tree | 77.482% | 63.741% | 61.161% | 92.444% | 73.707% |
| `per_axis` (39) | NN (`float32`) | 66.344% | 65.127% | 73.214% | 60.889% | 66.394% |
| `per_axis` (39) | NN (`int8`) | 68.765% | 64.434% | 73.661% | 61.333% | 67.048% |
| `ori_indep` (17) | Decision Tree | 78.450% | 67.206% | 37.946% | 94.000% | 69.401% |
| `ori_indep` (17) | NN (`float32`) | 68.523% | 70.439% | 59.821% | 99.333% | 74.529% |
| `ori_indep` (17) | NN (`int8`) | 69.249% | 70.439% | 59.821% | 99.333% | **74.711%** |
| `both` (56) | Decision Tree | 67.554% | 81.062% | 61.161% | 92.444% | 75.555% |
| `both` (56) | NN (`float32`) | 65.617% | 61.663% | 72.321% | 63.111% | 65.678% |
| `both` (56) | NN (`int8`) | 65.860% | 61.663% | 72.768% | 76.000% | 69.073% |

Before the idle filter the same evaluation gave 76.1 % for `ori_indep` int8: the silent windows labelled "loose" were easy to "get right" for the wrong reason, so the lower number is the more honest one.

- **Ablation & export:** `ori_indep` (17 features) has the highest mean LOSO NN accuracy, int8 (74.7 %) and float32 (74.5 %), with the fewest features, so it is exported. The `both` tree scores 75.6 %, but trees vary a lot between folds (`ori_indep` tree: 37.9-94.0 %), and the NN is the model this project deploys.
- **Caveat on int8 vs float:** in the `both` set, `day4` int8 (76.0 %) beats float32 (63.1 %) with only 86.2 % agreement: out-of-range features are clipped at the int8 input limits and happen to land on the right class. That is luck, not a quantisation gain.
- **Where it still fails (`ori_indep` int8 NN):**
  - `day2` imbalance: 22 of 150 recognised (127 predicted loose).
  - `day3` normal: 0 of 150 (all predicted imbalance). That day's propeller had a strong 1X of its own (see the day3 dataset notes), which looks like imbalance.
  - `day1` normal: 68 of 142 (72 predicted loose).
  Separating imbalance from loose, and a "normal" with residual imbalance from a real imbalance, across rebuilds is the main open problem. With only 4 sessions, each LOSO number rests on one rebuild, so the per-session spread (60-99 %) matters more than the mean.
- **Final all-sessions export (`ori_indep`, 17 features, 1,744 windows):** session-grouped CV 81.3 % (`l2_reg=0.01, lr=0.001, epochs=100, batch_size=16`), `ml/out/model_int8.tflite` **3,632 B**, int8 vs float32 agreement 99.94 % (1743/1744). Decision tree for the firmware baseline: depth 3, 13 nodes (`ml/export_tree.py` -> `ml/out/tree_model.h`).

## Hardware result: on-device feature extraction (Phase 3A, 2026-12-07)

The ESP32 computes the same 59 features as `ml/features.py` in a `dsp` task (priority 4, below the window task; moved from core 0 to core 1 in Phase 3C). The window task hands over a full window by buffer index (double buffer), so it never copies or waits. Measured on the ESP32 (real MPU, sensor data-ready clock, raw DATA streaming still on):

| Measurement | Result |
|---|---|
| Boot self-test: 10 real windows x 59 features vs Python | **PASS 590/590**, worst feature at 1.9 % of the tolerance (tolerance: 1e-3 relative + 1e-5 absolute) |
| `features_compute` time, 100 live windows | min 890 / avg 953 / max 1224 us (0.4 % of the 256 ms window period) |
| Windows analysed / skipped | 137 / 0 in 36 s |
| Sampling with the dsp task running | 999.3 Hz, jitter 9-11 us, dropped=0, overruns unchanged at the startup value |
| Free stack (bytes) | dsp 2412, window 1756, sampler 2004 |

The C code sums in float32 sequentially while numpy sums pairwise; a PC simulation of the C arithmetic predicted the same worst case (2.1 % of the tolerance) before flashing. The Hann window is computed in double and rounded to float32 to equal `np.hanning(256)` bit for bit. The raw DATA stream can now be switched off (`PROJECT_STREAM_RAW`); it stays on by default for recording.

## Hardware result: on-device inference (Phase 3B, 2026-12-07)

Each window: features -> idle gate -> primary model (Kconfig: int8 NN or decision tree) -> health score and debounced events; the other model also runs for comparison. One line per window:
`RESULT,<window>,<class>,<p_normal>,<p_imbalance>,<p_loose>,<health>,<infer_us>,<label>,<model>,<other_model_class>`
(`<label>` is the recording label, i.e. ground truth during a test). Health = 100 x P(normal), exponential moving average over ~8 windows. An `EVENT,...,fault,<class>` line needs the same fault class in 3 consecutive windows, and `cleared` needs 3 normal windows, so one odd window never raises or clears an alarm.

| Measurement (ESP32-D0WD-V3 @ 240 MHz) | int8 NN (TFLite Micro) | Decision tree (Model A) |
|---|---|---|
| Boot self-test vs Python, 10 real windows | raw int8 outputs 30/30 exact, class 10/10 | class 10/10 |
| End to end from raw windows (C features -> model) | 10/10 | 10/10 |
| Latency, self-test (nothing else running) | avg 404 us (312-1064) | avg 9 us (2-54) |
| Latency, live with raw DATA streaming (100 windows) | avg 885 us (779-1107) | not measured separately |
| Model in flash | 3,632 B | 13 nodes |
| Tensor arena | 1,100 B used, 2,048 B reserved | none |
| Held-out accuracy (LOSO mean, Python) | 74.7 % | 69.4 % |
| Live accuracy, new motor + new rebuild (`live2`, 180 windows) | **92.2 %** (166/180) | **89.4 %** (161/180) |

Whole app (`idf.py size`): 368 KB binary (65 % of the app partition free); DRAM 43.5 KB static (24 %), free heap after init 221 KB. TFLite Micro adds 33 KB of code; ~30 KB is the self-test reference data (can be switched off in menuconfig).

The live latency is wall-clock time in the `dsp` task (priority 4), which the window task (priority 5) pre-empts while it prints the 5 KB DATA line of the next window; with raw streaming off it should be close to the self-test figure (not yet measured). The live latency row was measured with the model before the idle filter, which has the same architecture and size. Motor off (95 windows): every window `idle`, no events.

**Live test on the fan (`live2`, 2026-12-07).** Recorded with `tools/live_eval.py` after training, on a **replacement motor** (same model) and a fresh rebuild, so neither the motor nor the mounting was in the training data. Both models classified the same 180 windows (60 per class, ~15 s each, after a 10 s settle):

![Live confusion matrices](figures/live2_confusion_matrices.png)

| True class | NN: normal / imbalance / loose / idle | NN recall | Tree: normal / imbalance / loose / idle | Tree recall |
|---|---|---:|---|---:|
| normal | **55** / 0 / 4 / 1 | 91.7 % | **56** / 0 / 3 / 1 | 93.3 % |
| imbalance | 0 / **60** / 0 / 0 | 100.0 % | 0 / **58** / 2 / 0 | 96.7 % |
| loose | 0 / 0 / **51** / 9 | 85.0 % | 3 / 1 / **47** / 9 | 78.3 % |
| **accuracy** | | **92.2 %** | | **89.4 %** |

- The 9 `idle` windows in loose are consecutive (~2.3 s): the motor stalled briefly with the loose mount, and the idle gate correctly refused to classify them. They are counted as wrong here; excluding them, the NN is 166/170 (97.6 %).
- Mean health score: normal 92.2, imbalance 0.0, loose 0.5. (Fault EVENTs fired during the 10 s settle time and were not recorded by the first version of `live_eval.py`; fixed since.)
- Read this as one held-out session, not as the expected accuracy: the 4-session LOSO mean (74.7 %) varies 60-99 % between rebuilds, and this rebuild landed at the high end.
- An earlier attempt (`live1`) was stopped: the previous motor slowed to a standstill during "normal". The firmware reported 37 of its 60 windows as `idle` with no false fault alarm, which is the behaviour the idle gate was added for.

## Hardware result: Wi-Fi + MQTT uplink (Phase 3C, 2026-12-08)

ESP-IDF's `esp_wifi` and `mqtt` only. Topics `pdm/<mac>/status` (retained; on state change + 30 s heartbeat; last will `{"state":"offline"}`), `pdm/<mac>/event` (debounced fault / cleared, QoS 1, ring buffer of the last 16 while offline), `pdm/<mac>/metrics` (every 60 s). Wi-Fi reconnects with backoff 1 s -> 30 s. Task watchdog on the window, dsp and uplink tasks. Wi-Fi credentials live only in `sdkconfig` (git-ignored). Verified: status and metrics arrive in MQTT Explorer and in an independent subscriber (retained status, 30 s heartbeat, SNTP time).

Two problems found by measuring, and fixed:

| Problem (measured) | Cause | Fix | After |
|---|---|---|---|
| ~595 samples dropped per Wi-Fi connection attempt (1,188 in the first 10 s) | WPA2 key derivation: ~0.6 s of CPU in the priority-23 Wi-Fi task on core 0 starved the window task there | window + dsp tasks moved to core 1 (the sampler barely uses it) | 0 dropped |
| Then: sampler overruns +3 per second | stdout writes one character at a time (~15,000 driver calls per DATA line), now on the sampler's core | one `uart_write_bytes()` per line under the stdout lock | queue peak 130 -> 16 samples; overruns: see below |

Sampling with Wi-Fi on vs off (same boot, console command `wifi off`, real MPU):

| Phase | Duration | New overruns | Dropped | Jitter |
|---|---|---|---|---|
| Wi-Fi on, MQTT connected | 45 s | 4 (one burst) | 0 | 7-12 us |
| Wi-Fi radio off | 65 s | 8 (two bursts) | 0 | 7-17 us |

Wi-Fi makes no measurable difference. The remaining overruns come in bursts of exactly 4 missed samples about once a minute, with Wi-Fi on or off (over 12 min: 93 overruns, i.e. ~0.01 % of samples, each burst discarding one window); the cause is not yet found. Connecting to a phone hotspot: the first attempt fails (reason 202, auth fail), the retry succeeds; IP after 4-11 s, MQTT after 5-13 s.

**Router-off test (2026-12-09).** Phone hotspot switched off for ~3 min while the fault state was changed on the rig (weight on, weight off); serial log on the node, plus an independent MQTT subscriber on the laptop (on a different network).

| Measurement | Result |
|---|---|
| Broker publishes the last will `{"state":"offline"}` | **16 s** after the link was lost (keepalive 15 s; the broker waits up to 1.5x) |
| Events raised while offline | **5 raised, 5 delivered, 0 lost**, in order, original timestamps, `"buffered":true` |
| Reconnect once the AP was visible again | AP found -> IP 2.4 s -> MQTT 5.3 s -> ring flushed 0.2 s later (**~7.9 s**) |
| Extra delay from the backoff | up to 30 s (retries had backed off to the 30 s maximum) |
| Sampling during the outage | 0 dropped; health score and state kept updating |

Found during this test, then fixed and re-tested the same day:

| Problem (run 1) | Fix | Run 2 (same procedure) |
|---|---|---|
| Motor noise on the INT wire: extra data-ready pulses, tick rate 1,007-1,017 Hz, periods down to 0-30 us | the driver reads INT_STATUS (0x3A) in the same burst as the sample; no "new data" flag = noise pulse, skipped and counted (`spur`); missed samples counted from elapsed time, not from the pulse count | tick rate 999.3 Hz with the motor on; ~1,450 noise pulses rejected (~15/s) |
| False "loose" events at motor start (spin-up looks like rattling, ~5 windows) and one from a "loose" run continuing across a motor stop | no health/event updates for 8 windows (~2 s) after idle -> running; idle windows reset the debounce run | 2 events, both correct (fault imbalance with the weight on, cleared after removing it); 0 false alarms |
| (run 2 outage) | – | 2 of 2 offline events delivered; AP found -> IP -> MQTT in 6.6 s, flush 0.14 s later |

**Still open: motor noise also reaches the I2C bus.** In run 2, with the motor on: 62 I2C read errors (one 2.2 s sensor dropout, recovered automatically), ~250 duplicate readings, sample-time jitter 140-300 us (bursts ~950 us; 6 us with the motor off), and ~28 % of windows discarded for gaps. Classification and events were still correct, and the day1-day4 datasets are unaffected (all intervals 973-1,001 us), so this is specific to the replacement motor and today's wiring. The fix is electrical, not software: a 0.1 uF capacitor across the motor terminals, short I2C/INT wires routed away from the motor leads, and more distance between motor and sensor.
