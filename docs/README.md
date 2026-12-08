# docs

- [RESULTS.md](RESULTS.md): full Phase 1–3 hardware benchmarks, datasets (`day1`–`day4`), and ML ablation tables.
- [LESSONS.md](LESSONS.md): six hardware and ML problems diagnosed by measurement.
- [REFERENCE.md](REFERENCE.md): sensor configuration, mock vs real, sampling design, DATA line format, recording a dataset, reading the log lines.
- [AUDIT.md](AUDIT.md): Week 1 code audit, the problems found and how they were fixed.
- [DATA_PROTOCOL.md](DATA_PROTOCOL.md): real-data collection protocol (mounting, fault setups, variations, multi-day split).
- [architecture.svg](architecture.svg): dual-core hardware & FreeRTOS firmware block diagram.
- `figures/`: FFT spectra (`day1`–`day4`), live confusion matrices (`live2_confusion_matrices.png`), and LOSO per-session accuracy (`loso_per_session_accuracy.png`).

## Design decisions (worth explaining in interviews)

- **Sampling on the sensor's data-ready interrupt (measured, not assumed).** The first
  design used a 1 kHz esp_timer (better than vTaskDelayUntil, which is tied to the RTOS
  tick). On hardware it gave 2.8 % duplicate reads: the timer's ~190 us wobble against
  the sensor's own update moment meant some reads came before the next sample. Switching
  the clock to the sensor's INT pulse (GPIO ISR on core 1, timestamp in the ISR) gave
  0 duplicates and 10 us jitter. The timer is kept for mock mode and as a fallback.
- **Recovery must check the thing that actually failed.** An unplugged INT wire leaves
  I2C working, so "sensor answers on I2C" is not proof of recovery. The first version
  flapped offline/online 6x/s and over-counted the outage 12x. Now it waits for a real
  data-ready pulse before resuming.
- **Sensor placement decided by measurement.** On the motor body the signal is
  strongest, but the brushed motor's noise locked up the MPU (a power cycle was the
  only cure, which ruled out a loose wire). On the base 3-5 cm away: no lock-ups,
  and the 1X peak is still about 40x the noise floor.
- **Recording order is part of the experiment design.** The motor speed drifts
  ~15 % as it warms, so the classes are recorded in rotating blocks after a warm-up.
  Otherwise a model could separate the classes by speed (i.e. by time) instead of by fault.
- **Overrun detection via the notification count.** A count above 1 means missed
  slots. The sequence number skips ahead, so the loss is visible all the way to the CSV.
- **Gap-free windows.** A window with a missing sample is not a uniform time
  series and would corrupt the FFT, so it is discarded and counted, never patched.
- **Raw counts plus CRC32 on the wire.** No resolution loss, and the PC can prove each
  window arrived intact.
- **Mock sensor modelled on vibration physics.** Imbalance shows as 1X radial,
  looseness as harmonics, a sub-harmonic and impacts. The pipeline and features can
  be developed before the hardware exists, and mock data is always tagged and never
  mixed with real data.
- **Sensor recovery in the sampler.** A loose jumper costs about 1 s of data, not
  the whole recording session.
- **UART driver for the console.** Printing a 5 KB line no longer busy-waits the CPU,
  and a low-priority `console` task on core 0 (prio 2) accepts `label`, `status`,
  and `help` commands at runtime while discarding any partial window on label switch.
- **MPU6050 DLPF at 184 Hz.** Anti-aliasing for 1 kHz sampling (Nyquist 500 Hz).
- **Session-split evaluation and `dom_freq_hz` ablation (Phase 2B).** Training on
  `day1` and testing on rebuilt `day2` exposes mount/speed sensitivity that random
  window splits hide (`98.7%` CV on `day1` vs `65.1%` on `day2`). Removing `dom_freq_hz`
  left `day2` `int8` NN accuracy unchanged (`65.1111%`), so the 39-feature set is
  exported; re-taping between sessions shifted `imbalance` 1X energy from `az` to `ay`,
  showing why multi-session training or axis-invariant magnitude features matter for
  re-mounted sensors.
- **Deterministic `float32` feature specification.** `ml/features.py` uses explicit
  `float32` arithmetic, symmetric 256-point Hann windowing, unnormalised rFFT squared
  magnitudes, and exact 62.5 Hz (`16 * df`) band edges so Phase 3 C code can match
  Python against `ml/out/test_vectors.h` without hidden scaling.
- **Orientation-independent spectral features & LOSO ablation (Phase 2B.2).** Summing
  `|X_c[k]|^2` across `x, y, z` before extracting band shares, harmonic shares at
  `0.5x/1x/1.5x/2x/3x f0` (`f0` in `50–120 Hz`), broadband share, and max kurtosis/crest
  makes the 17-feature `ori_indep` representation independent of how the sensor is
  rotated (not of how firmly it is mounted). In 4-session Leave-One-Session-Out
  evaluation (`day1`–`day4`), `ori_indep` (17 features) achieved `76.1111%` (74.7 % after
  the Phase 3B idle filter) mean int8 NN
  accuracy (`3,632 B` `.tflite`), ahead of `per_axis` (39 features, `75.2222%`, inflated
  by a lucky int8 clipping effect on `day4`) and `both` (56 features, `67.8333%`). A
  likely but unproven reason: per-axis energies depend on each session's mounting.
- **Feature parity proved on the device, not assumed (Phase 3A).** The C port of
  `ml/features.py` runs the 10 real reference windows from `ml/out/test_vectors.h` at
  every boot and compares all 59 features with Python (PASS 590/590, worst at 1.9 % of
  the tolerance). Before flashing, a PC simulation of the C float32 arithmetic predicted
  the same margin, so the tolerance was chosen from measured rounding behaviour, not
  guessed. Building it also caught a generator bug: `ml/test_vectors.py` wrote `0f`, which
  is not valid C.
- **DSP hand-off by buffer index.** The window task fills one of two static window
  buffers and passes the full one to the `dsp` task as an index (queue of 1-byte
  indices); the `dsp` task copies it out and returns the buffer at once. Collection
  never waits on the FFT; if DSP ever falls behind, a window is skipped and counted
  (`feat_skip`) instead of stalling sampling. Measured: 0 skipped, ~0.95 ms per window.
- **A stopped machine is not a fault class (Phase 3B).** Testing the deployed model with
  the motor off showed it reporting "loose". The training data contained 56 windows
  recorded while the motor had stopped or stalled, labelled as faults (mostly "loose"),
  so the model had learned "silence = loose". Fix in both places: training drops windows
  below a measured vibration-power threshold (`ml/features.py: IDLE_TOTAL_POWER_LOG10`),
  and the firmware reports them as `idle` (threshold exported to `norm_params.h`, so the
  two cannot drift apart). Measured after the fix: 95/95 motor-off windows `idle`, no events.
- **Both models on every window.** The NN and the decision tree both run on every window
  (tree: ~9 us), so a live test scores them on exactly the same data instead of two
  separate runs with a motor whose speed drifts.
- **Core split by measurement, not by plan (Phase 3C).** The original plan kept core 0
  "free for Wi-Fi" with the window task on it. Measured: each Wi-Fi connection attempt
  (WPA2 key derivation in the priority-23 Wi-Fi task) starved the window task for
  ~0.6 s and ~595 samples were dropped. Moving the window and dsp tasks to core 1 fixed
  that, but exposed a second cost: newlib's stdout writes one character at a time
  through the UART driver, which on the sampler's core made it miss ~3 samples/s. One
  `uart_write_bytes()` per line removed both. Final split: core 1 = acquisition + ML,
  core 0 = connectivity.
- **The sensor confirms each sample, not the interrupt wire (Phase 3C).** With the
  replacement motor, noise on the INT wire produced fake data-ready pulses (tick rate up
  to 1,017 Hz). The data-ready flag (INT_STATUS, 0x3A) sits directly before the accel
  registers, so reading 7 bytes instead of 6 tells the sampler whether a pulse carried a
  real sample, at no extra I2C transaction. Missed samples are now counted from elapsed
  time, because fake pulses also inflate the notification count.
- **Events ignore the motor's start-up.** Spin-up windows look like a loose mount, so the
  first ~2 s after idle -> running neither move the health score nor raise events, and
  a run of identical predictions cannot continue across a stop. Measured: false "loose"
  alarms at every start before; none after.
