#!/bin/sh
# Runs inside QNX as root, after `make deploy`. Usage: sh ./demo.sh <node_id>
# Starts the supervisor, shows /dev/pdm and thread priorities, then:
#   crash test (kill -9 the worker), hang test (kill -STOP), CPU-load test.
NODE=${1:?usage: sh ./demo.sh <node_id>}
cd /root 2>/dev/null || cd ~
step() { echo; echo "===== $(date +%T) $*"; }
wpid() { pidin -f an 2>/dev/null | awk '$2 ~ /pdm_gateway$/ {print $1}' | head -1; }
./pdm_supervisor -n "$NODE" > sup.log 2>&1 &
SUP=$!
sleep 12
step "ls -l /dev/pdm ; cat /dev/pdm"; ls -l /dev/pdm; cat /dev/pdm
step "thread priorities (pidin)"; pidin -p pdm_gateway -f "abhNp" 2>/dev/null || pidin | grep pdm
P=$(wpid); step "CRASH TEST: kill -9 worker $P"; kill -9 "$P"
sleep 6; cat /dev/pdm
P=$(wpid); step "HANG TEST: kill -STOP worker $P (frozen, not dead)"; kill -STOP "$P"
sleep 5; cat /dev/pdm | grep -E "state|health|worker|supervisor"
sleep 3
step "LOAD TEST: 4 CPU hogs at default priority 10 for 12 s"
./pdm_cpuload -t 4 -p 10 -s 12 &
sleep 12; cat /dev/pdm | grep -E "timing|wake|worst|priorities"
sleep 3; step "final: cat /dev/pdm"; cat /dev/pdm
kill -TERM $SUP; sleep 2
step "supervisor log"; cat sup.log
