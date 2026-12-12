#!/bin/bash
# Boot the QNX 8.0 x86_64 image in QEMU with user-mode (NAT) networking.
# Works under WSL2 without bridges/sudo. Host port 2222 -> guest ssh 22.
# Copy into the mkqnximage directory (e.g. ~/qnxvm) next to output/.
# Usage: ./run-qnx.sh        (interactive console, Ctrl-A then X to quit)
#        ./run-qnx.sh -h     (headless, console log in output/qemu.out)
cd "$(dirname "$0")"
args=(qemu-system-x86_64 -smp 2 -enable-kvm -cpu host -m 1G
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0
  -netdev user,id=net0,hostfwd=tcp::2222-:22
  -device virtio-net-pci,netdev=net0,mac=52:54:00:4f:f6:42
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0
  -pidfile output/qemu.pid -nographic -kernel output/ifs.bin)
if [ "$1" = "-h" ]; then
  rm -f output/qemu.out
  "${args[@]}" -serial file:output/qemu.out </dev/null >/dev/null 2>&1 &
  echo "QNX started headless (pid file output/qemu.pid, log output/qemu.out)"
else
  "${args[@]}" -serial mon:stdio
fi
