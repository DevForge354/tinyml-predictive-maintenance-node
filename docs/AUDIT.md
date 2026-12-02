# Code audit: Week 1 acquisition pipeline (2026-12-01)

Scope: sensor driver, mock sensor, sampling pipeline, CSV logger.
Method: code review, then builds in both configurations, then host-compiled
tests of the CRC and mock signal, plus a replay test of the logger.
**No hardware testing yet.**

## Problems found and fixed

| # | Severity | Problem | Fix | Files |
|---|----------|---------|-----|-------|
| 1 | High | Mock `imbalance` and `loose` produced identical signals, so the classes could not be separated | Three physics-based patterns: 1X radial (imbalance); harmonics, 0.5X and impacts (loose). Plus speed drift and configurable noise | mock_sensor.c/.h, sensor.c, Kconfig |
| 2 | High | Output in integer milli-g: 8x coarser than the sensor's 0.122 mg/LSB | Send raw counts plus `lsb_per_g` | pipeline.c |
| 3 | High | No recovery after the sensor drops out, and a frozen sensor went undetected | Offline after 20 errors, recover every 1 s (bus reset + re-config); stuck = 100 identical reads | pipeline.c, mpu6050.c, sensor.c |
| 4 | High | A window could contain a gap; the PC then assigned wrong sequence numbers | Windows are gap-free: on a gap the partial window is discarded and counted | pipeline.c, log_to_csv.py |
| 5 | Medium | No integrity check on DATA lines; a garbled digit went undetected | CRC32 per line, verified by the logger | pipeline.c, log_to_csv.py |
| 6 | Medium | DATA header could overflow its buffer (64 B reserved, about 100 B worst case); unchecked `snprintf` return | 192 B header reserve, every `snprintf` checked | pipeline.c |
| 7 | Medium | `q_free_min` showed the instantaneous value, not the minimum | Real `q_peak` tracked per period | pipeline.c |
| 8 | Medium | Jitter max reset by one core while written by the other (lost updates) | All shared stats in one struct under a spinlock | pipeline.c |
| 9 | Medium | `rate` counted queued samples, so a slow logger looked like a slow sensor | Separate `timer` Hz (slots) and `read` Hz (successful reads) | pipeline.c |
| 10 | Medium | Console busy-waited on the UART FIFO (~60 ms per window, ~20% of core 0) | UART driver with a 16 KB TX ring buffer | app_main.c, main/CMakeLists.txt |
| 11 | Low | WHO_AM_I accepted any value including 0x00/0xFF; config writes not verified | Allow-list of compatible IDs; write + read-back of each register | mpu6050.c |
| 12 | Low | I2C timeout of 10 ms: one hung transfer cost 10 sample slots | 5 ms | mpu6050.c |
| 13 | Low | Labels unchecked on the PC; mock and real data could be mixed | `--label` required and enforced; source mixing refused | log_to_csv.py |
| 14 | Info | Unsynchronised ESP32 and MPU6050 clocks can duplicate or skip samples | **Measured** (`dup` counter) and documented; design change deferred until measured on hardware | mpu6050.c, README |

## Reviewed and left unchanged (already correct)

- Signed conversion `(int16_t)((hi << 8) | lo)`: correct two's complement on GCC.
- Sample ordering: single producer, single consumer, FIFO queue, so order is preserved.
- Task priorities and core pinning: the sampler (core 1, prio 22) is isolated from logging and future Wi-Fi.
- Memory: all buffers are static or created once at boot, with no heap use in the loops, so there are no leaks.
  RAM used by the pipeline: queue 12 KB, window 6 KB, line buffer 5.5 KB, UART TX 16 KB (about 40 KB of the ESP32's ~300 KB).
- Stack sizes (4 KB each): kept. Stack high-water marks are now reported every 5 s so this can be checked on hardware.
- esp_timer plus notification sampling design.

## Not done (out of scope or needs hardware)

- Data-ready interrupt or FIFO-based sampling (depends on the measured `dup` rate).
- Runtime label switching over UART.
- Any hardware performance claim.
