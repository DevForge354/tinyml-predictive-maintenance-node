# Reference

Moved from the README (unchanged except for links and the counters added in Phase 3):
sensor configuration, switching from mock to real, the sampling design, the DATA line
format, how to record a dataset, and how to read the `stats:` / `health:` log lines.
Measured results are in [RESULTS.md](RESULTS.md).

## Sensor configuration

All options are under `idf.py menuconfig` -> **TinyML PdM Node**:

| Option | Default | Meaning |
|--------|---------|---------|
| Use mock sensor | **y** | simulated data, no hardware needed |
| Mock: fan rotation frequency | 40 Hz | the simulated 1X (2400 RPM) |
| Mock: noise amplitude | 10 mg | robustness testing |
| Sample rate | 1000 Hz | |
| Samples per window | 256 | power of two for the FFT |
| Recording label | normal | default label at boot; switchable at runtime via UART `label` command (also selects the mock fault) |
| I2C SDA / SCL / clock / address | 21 / 22 / 400 kHz / 0x68 | real sensor only |

MPU6050 settings (fixed in `mpu6050.c`): +-4 g range (8192 LSB/g), DLPF 184 Hz
(anti-aliasing for 1 kHz), internal rate 1 kHz, PLL clock. Each register is
**written and read back** during init.

### Switching from mock to real

1. Wire the sensor as above.
2. `idf.py menuconfig` -> TinyML PdM Node -> uncheck **Use mock sensor**.
3. `idf.py build flash monitor`, then check for `WHO_AM_I = 0x68` and
   `Configured and verified`. Clones (0x70, 0x71, 0x72, 0x73, 0x98) print a warning
   and still work. 0x00 or 0xFF is rejected, since that usually means a wiring fault.

## Sampling architecture

| Element | Design | Why |
|---------|--------|-----|
| Clock (real sensor) | the sensor's **data-ready pulse** on INT -> GPIO ISR on core 1 -> task notification; timestamp taken in the ISR | every read is a fresh sample: measured `dup` went from 28/s with a free-running timer to 0, jitter from 196 us to 10 us |
| Clock (mock, or `SAMPLING_DRDY=n`) | 1 ms periodic `esp_timer` -> task notification | microsecond resolution, not tied to the RTOS tick |
| No data-ready pulse for 20 ms | sensor offline; on recovery, wait for a real pulse before resuming | an unplugged INT wire is detected in 20 ms and named in the log |
| Startup | probe, then on failure clear the I2C bus (9 SCL pulses) and retry; init retried every 3 s | a sensor left holding SDA low after an ESP32 reset no longer blocks boot |
| Sampler | core 1, priority 22, never blocks on the queue | acquisition is isolated from Wi-Fi/MQTT on core 0 |
| Window + dsp tasks | core 1, priorities 5 and 4 | measured: on core 0, each Wi-Fi connection attempt starved the window task and ~595 samples were dropped |
| Missed ticks | notification count > 1 -> `overruns`, seq skips ahead | losses stay visible downstream |
| Timestamps | `esp_timer_get_time()` just before each read | measured, not assumed |
| Queue | 512 samples (2 windows, 12 KB) | absorbs a full UART stall |
| Windows | 256 **contiguous** samples. A gap discards the partial window | the FFT needs a uniform time series |
| Output | UART driver with 16 KB TX ring buffer, one `uart_write_bytes()` per line | printing doesn't busy-wait the CPU; stdout would make ~15,000 lock calls per DATA line (one per character) |
| Console | core 0, priority 2, 4 KB stack | reads UART commands (`label normal\|imbalance\|loose`, `status`, `uplink`, `wifi on\|off`, `help`) without preempting sampling or windowing; label switches discard partial windows |
| Sensor fault | 20 consecutive read errors -> offline; retry recovery every 1 s | survives a loose jumper without a reset |
| Stuck sensor | 100 identical readings in a row -> treated as a read error | catches a frozen or brown-out chip |

### DATA line format (v2)

```
DATA,2,<source>,<label>,<window_id>,<first_seq>,<n>,<t_first_us>,<t_last_us>,<lsb_per_g>,ax0,ay0,az0,...,*<CRC32>
```

Values are raw signed counts (g = count / 8192). `source` is `mock` or `mpu6050`.
The CRC32 is the same as Python's `zlib.crc32` over everything before `,*`.

## Recording data

Follow [docs/DATA_PROTOCOL.md](DATA_PROTOCOL.md) for sensor mounting, fault
creation, variation guidelines, and the two-day session split.

Record all three classes in one session without re-flashing (recommended):

```
pip install pyserial numpy matplotlib
python tools/record_session.py --port COM7 --windows 150 --rounds 3 --settle 10 --session day1
```

After each label switch the script discards `--settle` seconds of data (default 3 s)
so motor spin-up is never recorded, and it stops with an error if the firmware does not
confirm the label switch. `--rounds 3` records the classes in rotating blocks
(normal, imbalance, loose, three times over), because the motor's speed drifts as it
warms up and one long block per class would tie each class to its own speed range.
The script refuses a `--session` name that already has files. Host test:
`python tools/test_record_session.py`.

Or record a single class:

```
python tools/log_to_csv.py --port COM7 --label normal --out data/raw/mpu6050_normal_day1.csv --windows 150
```

Inspect counts, time series, and average 0-500 Hz Hann-windowed FFT spectra
(saved to `docs/figures/`):

```
python tools/inspect_data.py "data/raw/mpu6050_*_day1.csv"
```

The logger **rejects** windows with a bad CRC, malformed lines, a label that
differs from `--label`, or a source that differs from what is already in the
file (mock and real data are never mixed). CSV columns:
`source,label,window_id,sample_idx,seq,t_us,ax_g,ay_g,az_g`. `t_us` is
interpolated between the window's measured first and last timestamps.

Naming convention: `data/raw/<source>_<label>_<session>.csv`, for example `mock_loose_test.csv`.

## Performance metrics

Every 5 s the firmware prints two lines:

```
I (10345) stats: target=1000Hz tick=999.2Hz read=999.2Hz period=999..1010us mean=1000us jitter=10us | dropped=0 overruns=0 read_err=0 q_peak=160/512
I (10345) health: src=mpu6050 windows=19 discarded=0 gap_samples=0 | down=0 down_slots=0 recov=0 i2c_err=0 dup=3 sat=0 stuck=0 | stack_free sampler=2900 window=2700 console=3100
```
*(illustrative values, not a measurement; since Phase 3 the health line also has `spur`, `feat_us`, `infer_us`, `idle`, `feat_skip` and the `dsp` stack)*

| Field | Healthy | If not |
|-------|---------|--------|
| tick / read | about 1000 Hz (data-ready: the sensor's own rate, measured 999.2 Hz) | read < tick means sensor errors. Note: the report in which an outage ends shows an inflated tick rate, because the lost slots are counted all at once |
| period, mean, jitter | jitter is measured against the *measured* mean period | sampler being delayed |
| dropped | 0 | window task too slow (queue full) |
| overruns | 0 | sampler missed timer ticks |
| read_err, i2c_err | 0 | wiring, pull-ups, loose jumper |
| q_peak | well under 512 | approaching 512 means drops are about to happen |
| discarded, gap_samples | 0 | some loss happened, see the counters above |
| down, recov | 0 | the sensor dropped out (and recovered) |
| dup | low (see limitations) | clock mismatch between the ESP32 and the MPU6050 |
| sat | 0 | vibration over +-4 g: switch to +-8 g |
| stack_free | > 512 bytes | increase the task stack |
| spur | low; rises only with motor noise on the INT wire | fake data-ready pulses, rejected by the INT_STATUS check (added in Phase 3C) |
| feat_us, infer_us | ~1 ms each (min/avg/max over 100 windows) | the dsp task is being starved |
| idle | rises while the motor is off | windows below the running-motor power threshold, not classified |
| feat_skip | 0 | the dsp task still held the other window buffer; that window was not analysed |
