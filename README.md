# TinyML Predictive Maintenance Node

An ESP32 node that listens to a fan's vibration with an MPU6050 accelerometer and
classifies its health on-device (**normal / imbalance / loose mount**) with a
TinyML model. It publishes only fault events and a health score over MQTT.

> **Status: Week 1, data acquisition.** Sampling, windowing, sensor fault handling
> and the dataset logger are done. Features, inference and uplink are stubs.
> All results so far are **compile-tested only**; nothing has been measured on
> hardware yet (see [Performance metrics](#performance-metrics)).

## Block diagram

```
 USB fan --vibration--> MPU6050 --I2C 400 kHz--> ESP32 (ESP-IDF 5.5, FreeRTOS)

 core 1                                     core 0
 ------                                     ------
 esp_timer 1 kHz --notify--> [sampler]      [window task] --> UART driver (16 KB TX ring)
                              | read accel        ^   format + CRC32       | 921600 baud
                              | timestamp         |                        v
                              +--- queue (512) ---+                 PC: tools/log_to_csv.py
                                                                         -> labeled CSV
         (Week 2) features: RMS, FFT bands   (Week 3) TFLite Micro -> MQTT events + health
```

## Hardware connections

| MPU6050 | ESP32 DevKit | Note |
|---------|--------------|------|
| VCC     | 3V3          | not 5V |
| GND     | GND          |       |
| SDA     | GPIO21       | configurable in menuconfig |
| SCL     | GPIO22       | configurable in menuconfig |
| AD0     | GND          | address 0x68 (0x69 if tied to 3V3) |
| INT     | not connected | see Known limitations |

Mount the sensor rigidly on the fan body, not a blade. Power the fan from a
separate USB port or power bank. Keep I2C wires short (under 20 cm).

## Project layout

```
main/                  app_main.c (console + startup), Kconfig.projbuild (all options)
components/sensor/     sensor.h common API, mpu6050.c (real), mock_sensor.c (simulated)
components/pipeline/   timer-driven sampler, gap-free windowing, DATA output, stats
components/features/   (stub) RMS / FFT band features
components/inference/  (stub) on-device classifier
components/uplink/     (stub) Wi-Fi + MQTT
tools/log_to_csv.py    serial -> validated, labeled CSV
tools/record_session.py interactive 3-class session recorder (switches labels over UART)
tools/inspect_data.py  window counts + time-series & 0-500 Hz FFT plots (docs/figures/)
docs/                  design notes, code audit, and recording protocol (DATA_PROTOCOL.md)
```

## Build instructions (ESP-IDF 5.5)

Open an **ESP-IDF 5.5 PowerShell/CMD** (Start menu, or VS Code "ESP-IDF: Open
ESP-IDF Terminal"):

```
idf.py set-target esp32        # once
idf.py build
idf.py -p COM7 flash monitor   # your board's port; Ctrl+] exits the monitor
```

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
| Clock | 1 ms periodic `esp_timer` -> task notification | microsecond resolution, not tied to the RTOS tick |
| Sampler | core 1, priority 22, never blocks on the queue | acquisition is isolated from logging and from Wi-Fi on core 0 |
| Missed ticks | notification count > 1 -> `overruns`, seq skips ahead | losses stay visible downstream |
| Timestamps | `esp_timer_get_time()` just before each read | measured, not assumed |
| Queue | 512 samples (2 windows, 12 KB) | absorbs a full UART stall |
| Windows | 256 **contiguous** samples. A gap discards the partial window | the FFT needs a uniform time series |
| Output | UART driver with 16 KB TX ring buffer | printing doesn't busy-wait the CPU |
| Console | core 0, priority 2, 4 KB stack | reads UART commands (`label normal\|imbalance\|loose`, `status`, `help`) without preempting sampling or windowing; label switches discard partial windows |
| Sensor fault | 20 consecutive read errors -> offline; retry recovery every 1 s | survives a loose jumper without a reset |
| Stuck sensor | 100 identical readings in a row -> treated as a read error | catches a frozen or brown-out chip |

### DATA line format (v2)

```
DATA,2,<source>,<label>,<window_id>,<first_seq>,<n>,<t_first_us>,<t_last_us>,<lsb_per_g>,ax0,ay0,az0,...,*<CRC32>
```

Values are raw signed counts (g = count / 8192). `source` is `mock` or `mpu6050`.
The CRC32 is the same as Python's `zlib.crc32` over everything before `,*`.

## Recording data

Follow [docs/DATA_PROTOCOL.md](docs/DATA_PROTOCOL.md) for sensor mounting, fault
creation, variation guidelines, and the two-day session split.

Record all three classes in one session without re-flashing (recommended):

```
pip install pyserial numpy matplotlib
python tools/record_session.py --port COM7 --windows 150 --session day1
```

After each label switch the script discards `--settle` seconds of data (default 3 s)
so fan spin-up is never recorded, and it stops with an error if the firmware does not
confirm the label switch. Host test: `python tools/test_record_session.py`.

Or record a single class:

```
python tools/log_to_csv.py --port COM7 --label normal --out data/raw/mpu6050_normal_day1.csv --windows 150
```

Inspect counts, time series, and average 0-500 Hz Hann-windowed FFT spectra
(saved to `docs/figures/`):

```
python tools/inspect_data.py data/raw/mpu6050_*_day1.csv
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
I (10345) stats: target=1000Hz timer=1000.0Hz read=1000.0Hz period=990..1010us jitter=10us | dropped=0 overruns=0 read_err=0 q_peak=40/512
I (10345) health: src=mpu6050 windows=19 discarded=0 gap_samples=0 | down=0 down_slots=0 recov=0 i2c_err=0 dup=3 sat=0 stuck=0 | stack_free sampler=2900 window=2700 console=3100
```
*(illustrative values, not a measurement)*

| Field | Healthy | If not |
|-------|---------|--------|
| timer / read | about 1000 Hz | read < timer means sensor errors |
| period, jitter | close to 1000 us | sampler being delayed |
| dropped | 0 | window task too slow (queue full) |
| overruns | 0 | sampler missed timer ticks |
| read_err, i2c_err | 0 | wiring, pull-ups, loose jumper |
| q_peak | well under 512 | approaching 512 means drops are about to happen |
| discarded, gap_samples | 0 | some loss happened, see the counters above |
| down, recov | 0 | the sensor dropped out (and recovered) |
| dup | low (see limitations) | clock mismatch between the ESP32 and the MPU6050 |
| sat | 0 | vibration over +-4 g: switch to +-8 g |
| stack_free | > 512 bytes | increase the task stack |

### Test status

| What | Status |
|------|--------|
| Builds: mock and real MPU6050 configurations | **passed** (ESP-IDF 5.5.6, no warnings) |
| CRC32: firmware algorithm vs Python `zlib.crc32` | **passed** (host-compiled test) |
| Mock classes are spectrally distinct | **passed** (host-compiled, FFT checked) |
| Logger validation (CRC, label, source, gaps) | **passed** (replay test) |
| Sample rate, jitter, drops on a real ESP32 (mock sensor) | **hardware-tested**, see below |
| Runtime `status` / `label` commands | **hardware-tested** (label switch also switches mock mode) |
| MPU6050 init, recovery after unplugging | **not yet tested on hardware** |

#### Hardware result: mock sensor, ESP32-D0WD-V3 @ 240 MHz (2026-12-03)

22 s capture, raw DATA streaming on, 921600 baud:

| Metric | Measured |
|--------|----------|
| Timer rate / read rate | 1000.0 Hz / 1000.0 Hz |
| Sample period (min..max) | 810..1190 us (jitter 190 us) |
| Overruns / dropped / discarded windows | 0 / 0 / 0 |
| Valid windows (CRC-checked on PC) | 85 of 85 complete lines, no sequence gaps |
| Queue peak | 141 / 512 |
| Free stack: sampler / window / console | 3496 / 1744 / 1908 bytes |

Bug found on hardware: the console was silently at **115200** baud because ESP-IDF 5.x
ignores `CONFIG_ESP_CONSOLE_UART_BAUDRATE` unless `CONFIG_ESP_CONSOLE_UART_CUSTOM=y`.
At 115200 the UART could not carry the ~20 KB/s raw stream: the read rate fell to 962 Hz,
with 38 missed samples/s, period 16..2366 us, and about half of all windows discarded (the
gap detection caught every one). Fixed in `sdkconfig.defaults`.

## Known limitations

1. **Unsynchronised clocks.** The ESP32 timer and the MPU6050's internal 1 kHz
   clock run independently, so occasionally the same sensor sample is read twice
   (counted as `dup`), or one is skipped. The fix is to sample on the MPU6050's
   data-ready INT pin or read its FIFO. That is planned if `dup` turns out to be
   significant on hardware.
2. **Timestamp = read time, not sensor time.** The true sampling instant is
   unknown within about 1 ms, plus the DLPF's 2 ms group delay. That is fine for
   spectra, but it is not phase-accurate.
3. **The mock is a model, not a measurement.** Real fan signatures will differ.
   Train and evaluate on real recordings, and use mock data only for pipeline testing.
4. When a recovery attempt **succeeds**, the timer slots that passed during it
   (about 150 ms, since recovery blocks) are counted as `overruns`, not `down_slots`.
5. **UART back-pressure disturbs sampling timing.** When the console cannot keep up
   (seen at 115200 baud), the sampler is woken late, not just the output delayed.
   The sample timer is dispatched from the esp_timer task on core 0, which shares
   that core with the UART output. At 921600 baud the residual jitter is about 190 us.
   Options if it matters: `ESP_TIMER_ISR` dispatch, or turning raw streaming off
   (planned for Phase 3).

## Roadmap

- [x] Week 1: sensor driver with fault recovery, 1 kHz FreeRTOS sampling, mock mode, validated CSV logger
- [ ] Week 2: dataset (3 classes x 100+ windows, 2+ sessions), features, model training
- [ ] Week 3: on-device features + inference, benchmarks, MQTT uplink
- [ ] Week 4: dashboard, demo video, write-up
