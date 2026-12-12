#!/bin/sh
# Inside QNX as root: the same CPU load, gateway without and then with SCHED_FIFO priorities.
# Usage: sh ./rt_compare.sh <node_id>   (feed it raw windows: tools/replay_raw.py or the ESP32)
NODE=${1:?usage: sh ./rt_compare.sh <node_id>}
cd /root 2>/dev/null || cd ~
./pdm_cpuload -t 4 -p 10 -s 60 &
sleep 1
echo "===== A: no real-time priority (-r 0 -R 0): gateway threads compete at priority 10 with the load"
./pdm_gateway -n "$NODE" -r 0 -R 0 > a.log 2>&1 &
P=$!; sleep 27; kill -TERM $P; wait $P
grep -E "^pdm_gateway|^metrics" a.log
echo "===== B: SCHED_FIFO dsp 30 / net 20 (default)"
./pdm_gateway -n "$NODE" > b.log 2>&1 &
P=$!; sleep 27; kill -TERM $P; wait $P
grep -E "^pdm_gateway|^metrics" b.log
