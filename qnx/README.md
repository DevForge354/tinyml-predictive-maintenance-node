# QNX 8.0 Edge Gateway

A QNX 8.0 gateway for the ESP32 vibration node. The ESP32 streams every raw 256-sample
accelerometer window over MQTT. The gateway re-runs the **same feature extraction and the same
int8 neural network + decision tree** on QNX, under real-time priorities and a crash-restarting
supervisor, and publishes its own verdict next to the node's.

```
ESP32 (MPU6500, 1 kHz) ──pdm/<id>/raw (1552 B binary, QoS 1)──► MQTT broker ──► QNX 8.0 gateway
      └─ on-device NN/tree ─► pdm/<id>/{status,event,metrics}        │  pdm_supervisor (resmgr /dev/pdm, shm, watchdog)
                                                                     │    └─ pdm_gateway  dsp thread SCHED_FIFO 30
                                                                     │                    net thread SCHED_FIFO 20
                                     web dashboard ◄── pdm/<id>/qnx/{status,result,event,metrics}
```

**Where the numbers come from:** all QNX measurements below were taken on **QNX 8.0 x86_64 running
in QEMU/KVM under WSL2** on a laptop, not on embedded QNX hardware. The ESP32 side was run on the
real board (ESP32-D0WD-V3 + MPU6500).

## What is QNX-specific

| Feature | Where | QNX API used |
|---|---|---|
| Real-time threads: dsp SCHED_FIFO 30, net 20, supervisor 40, memory locked | [src/pdm_gateway.c](src/pdm_gateway.c) | `pthread_attr_setschedparam`, `mlockall` |
| `/dev/pdm` device: `cat /dev/pdm` prints live state, timing, priorities, restarts | [src/pdm_supervisor.c](src/pdm_supervisor.c) | resource manager: `dispatch_create`, `resmgr_attach`, `iofunc_*`, `MsgReply` |
| Crash/hang supervisor: restarts the worker on exit or on a stalled heartbeat | [src/pdm_supervisor.c](src/pdm_supervisor.c) | `posix_spawn`, `sigtimedwait(SIGCHLD)`, heartbeat watchdog |
| Crash-consistent state hand-over (health, debounce, counters survive a `kill -9`) | [src/pdm_shm.h](src/pdm_shm.h) | POSIX shared memory `/pdm_shm`, double-buffered seqlock |
| No lost windows across a restart | [src/mqtt_lite.c](src/mqtt_lite.c) | MQTT QoS 1 + persistent session (`clean_session=0`), PUBACK after processing |

Code shared **unchanged** with the ESP32 firmware: `components/features/features.c`,
`features_selftest.c`, `inference_selftest.c`. [compat/](compat/) supplies the few ESP-IDF headers they
use (`esp_err.h`, `esp_log.h`, `esp_timer.h`) and a portable radix-2 FFT in place of esp-dsp. The NN
weights come from the same `model_int8.tflite` via [ml/export_nn_c.py](../ml/export_nn_c.py) and run with
TFLite's integer requantisation, so the output is bit-identical.

## Measured results (QNX 8.0 in QEMU)

| Test | Result |
|---|---|
| Feature self-test on QNX (vs Python reference) | 590/590 values match |
| NN self-test on QNX (raw int8 outputs vs TFLite) | 30/30 exact; 10/10 classes |
| Replay of recorded data (120 windows) | 120/120 processed; imbalance fault raised at window 42, loose at 96; median receive→result 29 µs |
| `kill -9` the worker | new worker ready in 1.2–1.6 ms, state restored from shm; back on MQTT in ~0.7–1.4 s |
| `kill -STOP` the worker (hang) | watchdog restart 2.3–3.0 ms after the 3 s heartbeat timeout |
| Windows lost across a `kill -9` (QoS 1, broker.emqx.io) | 0 in most runs (e.g. 150/150, confirmed by an independent subscriber); one run counted 6 gaps, cause not identified |
| Wake-up latency under 4 CPU-hog threads at priority 10 | **default priority: avg 7.0 ms, max 12.1 ms** → **SCHED_FIFO 30: avg 8 µs, max 17 µs** |
| Live ESP32 → EMQX → QNX (motor off) | 156 windows, 0 gaps / duplicates / drops through `kill -9` and `kill -STOP`; wake-up max 86 µs under load |

ESP32 side of the live run: 999.3 Hz sampling, 0 dropped samples, 234/234 raw windows per minute
delivered. Raw streaming uses its own MQTT connection and task, with Wi-Fi power save turned off. A
measured side effect: on-device feature time rose from 1.36 ms to 1.64 ms.

## Build and run

Needs: QNX SDP 8.0 (free non-commercial licence, installed with QNX Software Center), Linux or WSL2
Ubuntu with `qemu-system-x86`, `sshpass`, and Python 3 with `paho-mqtt` for the replay tool.

```bash
# 1. Build (cross-compile with qcc for QNX 8.0 x86_64)
source ~/qnx800/qnxsdp-env.sh
cd qnx && make                 # -> build-qnx/pdm_{selftest,gateway,supervisor,cpuload}
make HOST=1                    # optional: Linux build of selftest/gateway for quick testing

# 2. Make and boot a QNX 8.0 QEMU image (once)
mkdir ~/qnxvm && cd ~/qnxvm && mkqnximage --type=qemu --arch=x86_64 --build
cp <repo>/qnx/scripts/run-qnx.sh ~/qnxvm/ && ./run-qnx.sh     # login root / root

# 3. Copy the binaries in (from another terminal, while QNX runs)
cd <repo>/qnx && make deploy   # scp to root@localhost:2222

# 4. Inside QNX
./pdm_selftest                          # features + NN bit-exactness on QNX
./pdm_supervisor -n <node_id> &         # starts pdm_gateway under supervision
cat /dev/pdm                            # live status from the resource manager
```

No ESP32? Feed it recorded windows from the host:
```bash
python tools/replay_raw.py --node <node_id> data/raw/mpu6050_normal_day1.csv data/raw/mpu6050_imbalance_day1.csv
```

Demos (copy into QNX with `scp -P 2222 qnx/scripts/*.sh root@localhost:`):
- `sh ./demo.sh <node_id>`: `/dev/pdm`, thread priorities, crash test, hang test, CPU-load test.
- `sh ./rt_compare.sh <node_id>`: the same CPU load, gateway with and without real-time priority.

### Options

`pdm_supervisor -n node [-b broker] [-p port] [-q 0|1] [-r dsp_prio] [-R net_prio] [-w worker_path] [-t dsp_watchdog_ms]`
(defaults: broker.emqx.io:1883, QoS 1, priorities 30/20, watchdog 3000 ms). `pdm_gateway` takes the
same `-n -b -p -q -r -R` and can run alone; `-r 0 -R 0` disables real-time priorities.

## Topics

| Topic | Content |
|---|---|
| `pdm/<id>/raw` (from ESP32) | `"PDMW"`, version 1, axes 3, n 256, window_id u32, lsb_per_g 8192, rate 1000, then 768 int16 LE samples. See [src/pdm_wire.h](src/pdm_wire.h) |
| `pdm/<id>/qnx/result` | per window: class, tree, idle, probabilities, state, health, feat/nn/tree/wake/proc µs |
| `pdm/<id>/qnx/event` | debounced fault / cleared |
| `pdm/<id>/qnx/status` | retained; last will `offline` |
| `pdm/<id>/qnx/metrics` | every 10 s: windows, gaps, duplicates, drops, restarts, recovery time, timing stats |

The web dashboard ([dashboard/web](../dashboard/web)) shows all of this in its **QNX Edge Gateway** panel.

## Notes

- The public broker is **broker.emqx.io**. broker.hivemq.com delivered QoS 1 to persistent sessions
  only intermittently in testing, so QoS 1 recovery could not be relied on there. `-q 0` is a fallback.
- A fresh supervisor start clears the old broker session (no backlog of stale windows). A restart after
  a crash resumes the session, so windows queued during the outage are delivered.
- QoS 1 can redeliver; the engine ignores repeated `window_id`s and counts them as duplicates.
