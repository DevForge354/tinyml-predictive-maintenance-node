# Real-Data Collection Protocol

How to record reproducible vibration datasets with the real MPU (`source=mpu6050`),
so training and held-out test sets reflect the fault, not the mounting, the motor's
warm-up or the time of recording. Every rule below comes from a problem seen on the
real rig (see "Why" notes and the hardware results in the README).

## 1. Rig

| Part | Setup |
|---|---|
| Motor | Small brushed DC motor with a 4-blade plastic propeller, taped flat to a rigid box lid |
| Motor power | Samsung 5 V USB charger → USB-A to USB-C cable → TP4056 board, **input** holes (+/−, next to the USB-C port) → motor. B+/B−/OUT+/OUT− unused. Completely separate from the ESP32. |
| Sensor | MPU6500 board taped flat **on the box, 3–5 cm from the motor, not on the motor** |
| ESP32 | Taped down next to the box, USB to the laptop; USB cable taped so vibration cannot pull it |

Rules:
- **Sensor on the base, not on the motor.** *Why:* with the MPU taped on the motor,
  the brushed motor's electrical noise froze the MPU (no I2C answer even after the
  motor stopped; only a power cycle recovered it). On the base: 0 freezes, and
  1X is still 300–900 mg, about 40× the noise floor.
- **Route the MPU wires away from the motor power wires**, never crossing. Tape them
  down along the box with a small slack loop near the MPU.
- **Same orientation every session.** Mark the MPU's position and the direction of
  its X arrow on the box.
- **Wire check:** if a motor wire gets warm, unplug at once: something is shorted or
  the propeller is blocked.

## 2. Fault setups

| Class | How | Must check |
|---|---|---|
| `normal` | Propeller with no weight, motor taped down tight | – |
| `imbalance` | A small weight (rice-grain blob of Blu-Tack, or 2–3 layers of tape) **halfway along one blade**, taped over so it cannot fly off | `sat=0` in the health line, and the speed stays within ~15 % of normal |
| `loose` | No weight. Peel back one tape strip holding the motor, or put a folded paper under one end and re-tape loosely, so the motor rocks/rattles slightly | The propeller cannot touch the box or wires; the motor cannot fall |

*Why the weight is small:* a heavy weight (tested) clipped the sensor at ±4 g and
dragged the motor from ~102 Hz to ~47 Hz. A model would then learn "slow =
imbalance" instead of "1X grows = imbalance".

Expected signatures (measured, Test 4, 55 windows each):

| | normal | imbalance | loose |
|---|---|---|---|
| 1X peak, z | 876 mg | **1969 mg** | 556 mg |
| 2X/1X, y | 0.21 | 0.54 | **1.04** |
| energy > 150 Hz, y | 9 % | 48 % | **71 %** |
| kurtosis, y | 1.66 | 1.99 | **3.17** |

## 3. Speed drift: warm-up and rotating blocks

The motor speed drifts on its own: ~102 Hz cold, ~86 Hz after ~20 min of running.
If each class is recorded in one long block, each class gets its own speed range and
a model can learn the recording time instead of the fault. So:

1. **Warm up:** run the motor (no weight) for **3 minutes** before recording.
2. **Rotate the classes:** `--rounds 3` records normal → imbalance → loose three
   times, 50 windows each time (about 13 s per block).
3. **Settle:** `--settle 10` discards 10 s of data after each switch, while the
   motor gets back to speed.
4. To change setup between blocks: switch the motor off, change the weight/mount,
   switch it on, then press Enter.

## 4. Sessions (train vs. held-out test)

- **`day1`**: training set, 150 windows × 3 classes.
- **`day2`** (a different day): held-out test set, 150 × 3. Remove the weight and
  re-tape the motor in between, and recreate each fault from scratch, so day 2 tests
  new setups rather than the exact day-1 tape.
- Never reuse a session name: `record_session.py` refuses if files for that session
  already exist (after a reset, `window_id` restarts at 0, and two runs in one file
  would collide).
- `mock` and `mpu6050` data are always in separate files and never mixed.

## 5. Commands

Close `idf.py monitor` first (only one program can open the port). On this PC the
board is `COM3`.

```powershell
python tools/record_session.py --port COM3 --windows 150 --rounds 3 --settle 10 --session day1
python tools/inspect_data.py "data/raw/mpu6050_*_day1.csv" --prefix day1_
```

Day 2: same commands with `--session day2`.

### Acceptance checklist (per session)

- [ ] `health:` lines while recording: `down=0`, `sat=0`, `stuck=0`; `i2c_err` at most a few
- [ ] `stats:` lines: `dropped=0`; `overruns` stays at 5 (the startup value)
- [ ] `record_session.py` reports 150 windows per class; `corrupt` at most a few
      (USB CRC failures, about 1 in 50–150 windows, rejected correctly)
- [ ] `inspect_data.py` spectra show the differences from the table in section 2
