#!/bin/sh
# Runs the guest and compares what it printed with expected.txt.
# Usage: run.sh [qemu-system-x86_64 [machine]]
set -eu
D="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
# isa-debug-exit ends QEMU with status 1 when the guest is done.
timeout 60 "${1:-qemu-system-x86_64}" -accel nvmm -machine "${2:-pc}" -m 64 \
    -display none -no-reboot -net none -serial "file:$OUT/serial" \
    -device isa-debug-exit,iobase=0xf4,iosize=1 \
    -kernel "$D/taskswitch.elf" || [ $? -eq 1 ]
tr -d '\r' < "$OUT/serial" | diff "$D/expected.txt" - && echo PASS
