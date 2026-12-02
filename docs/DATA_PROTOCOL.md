# Real-Data Collection Protocol

This document defines how to record reproducible, separable vibration datasets
from the USB fan + MPU6050 node across multiple sessions. Follow this protocol
whenever recording `mpu6050` data so training and held-out evaluation sets
reflect real fault signatures rather than mounting or session artifacts.

## 1. Hardware & Sensor Mounting

- **Sensor orientation**: Mount the MPU6050 breakout flat on top of the fan
  motor housing or rigid shroud hub with **+Z pointing vertically upward**
  (static gravity ~`+1.0 g` on `az_g`) and **X/Y in the horizontal plane**
  (radial to the fan rotor). Keep the exact same orientation across every
  class and every day.
- **Rigid attachment**: Use thin double-sided acrylic/VHB tape or a zip-tie
  against a flat rigid surface on the fan body — **never** on a blade, and
  **never** dangling from jumper wires.
- **Wire strain relief**: Keep I2C wires (`VCC`, `GND`, `SDA`, `SCL`) under
  20 cm and tape/clip them onto the fan stand/neck with a gentle service loop so
  cable tension neither injects broadband tug noise nor disconnects a jumper.
- **Power**: Power the USB fan from a separate USB port or power bank rather
  than sharing a noisy port with the ESP32 if possible.

## 2. Fan Placement

- Place the fan squarely on a hard, flat desk/table surface. Do **not** place it
  on a soft mousepad, cloth, or uneven stack of papers, which damps vibration
  inconsistently across classes.
- Keep the fan at least 20 cm from walls or clutter so airflow turbulence does
  not vary between runs.

## 3. Fault Setups

Record all three classes (`normal`, `imbalance`, `loose`) in each session:

1. **`normal`**
   - Clean, undamaged blades; base seated firmly on all feet/pads; all stand
     screws snug; unobstructed airflow.
2. **`imbalance`**
   - Stick a small strip of electrical or masking tape (or a tiny piece of
     Blu-Tack) asymmetrically near the outer tip of **one** fan blade.
   - Check clearance by spinning the blade by hand first so it never strikes
     the shroud.
   - Verify `sat=0` in the `health:` log line (vibration stays within `±4 g`).
   - Physics check: imbalance creates a once-per-revolution radial force, so the
     FFT should show a clear **1X** peak increase on `ax_g` / `ay_g`.
3. **`loose`**
   - Introduce controlled mechanical looseness in the fan mount/stand — for
     example: back off the neck/base pivot screw by ~0.5–1 turn so the head can
     vibrate/chatter slightly, **or** place a thin rigid shim (~1 mm) under one
     corner of the base so the fan rocks/rattles slightly while running.
   - Do **not** loosen the MPU6050's own tape/mount relative to the motor body
     if you want to measure structural rattle rather than sensor detachment;
     keep the sensor bonded to the fan housing so it captures the housing rattle.
   - Physics check: looseness produces harmonics (`2X`, `3X`, `4X`), possible
     sub-harmonics (`0.5X`), and impact/rattle energy (often prominent on `az_g`).

## 4. Controlled Variation (Avoiding Overfitting)

A model trained on one exact tape weight and one exact fan speed can memorize a
single amplitude or frequency bin instead of the fault mechanism. Within each
150-window class recording, split windows across realistic operating variations:

| Class | Variation to include across the 150 windows |
|-------|---------------------------------------------|
| `normal` | If the fan has multiple speeds (e.g. Low/Med/High), record ~50 windows per speed. Otherwise keep steady operation across 2–3 slightly shifted desk positions (lift and set back down). |
| `imbalance` | Use **2–3 tape sizes/weights** (e.g., 1 layer small strip for ~75 windows, 2 layers or slightly larger strip for ~75 windows) and multiple fan speeds if available. Keep `sat=0`. |
| `loose` | Use **2 looseness severities** (e.g., ~75 windows mildly loose / thin shim, ~75 windows noticeably rattling) and multiple fan speeds if available. |

- After starting the fan or changing speed/setup, wait **15–30 seconds** for
  RPM to stabilize before pressing Enter to record.
- Note: if you pause between sub-variations inside one class, keep the recording
  clean by either choosing a variation upfront per sub-run or pausing only when
  prompted by `record_session.py`. (For sub-variations inside a single 150-window
  class, you can either run `record_session.py` with `--windows 75` twice using
  the same `--session` tag so `log_to_csv.py` appends cleanly, or record 150
  windows at one chosen variation per session.)

## 5. Multi-Session Plan (Train vs. Held-Out Test)

Record **at least 2 independent sessions on different days**:

- **Session 1 (`day1`)**: Training / cross-validation dataset (150 windows × 3 classes = 450 windows).
- **Session 2 (`day2`)**: **Strictly held-out test dataset** (150 windows × 3 classes = 450 windows).
  - Completely power down, remove the Day 1 tape/shim, and **re-create each
    fault setup fresh on Day 2** (re-apply tape, re-adjust looseness, re-seat fan).
  - This ensures Day 2 tests true generalization to fresh setups rather than
    memorized Day 1 mounting geometry.

Never mix `mock` and `mpu6050` files (`log_to_csv.py` and `record_session.py`
enforce separate `<source>_<label>_<session>.csv` files).

## 6. Recording & Verification Commands

Close `idf.py monitor` first, then run (replace `COM7` with your board's port):

```powershell
# Day 1 session (records data/raw/mpu6050_<label>_day1.csv)
python tools/record_session.py --port COM7 --windows 150 --session day1

# Inspect counts, time series, and average 0-500 Hz FFT spectra
python tools/inspect_data.py data/raw/mpu6050_*_day1.csv
```

Repeat on a different day with `--session day2`:

```powershell
python tools/record_session.py --port COM7 --windows 150 --session day2
python tools/inspect_data.py data/raw/mpu6050_*_day2.csv
```

### Session Acceptance Checklist

Before moving to feature extraction and training, confirm every item below:

- [ ] `stats:` and `health:` logs during recording show `dropped=0`, `overruns=0`, `read_err=0`, `down=0`, `sat=0`, `stuck=0`.
- [ ] All `stack_free` values (`sampler`, `window`, `console`) remain well above 512 bytes.
- [ ] `record_session.py` reports `150` saved windows per class and `corrupt=0 malformed=0`.
- [ ] `inspect_data.py` prints 150 windows for `normal`, `imbalance`, and `loose`.
- [ ] The generated PNGs in `docs/figures/` show visible spectral differences across classes (especially `1X` radial growth in `imbalance` and harmonics/broadband rattle in `loose`).
