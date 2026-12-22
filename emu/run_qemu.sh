#!/bin/sh
# SPDX-License-Identifier: MIT
# Run the stock TH-D74 firmware on the QEMU thd74 machine.
#   emu/run_qemu.sh [--fresh] [--secs N] [extra qemu args...]
# --fresh   start from emu/build/flash.pristine.bin (factory settings store)
# --secs N  stop after N seconds (default: run until killed)
# Environment: THD74_DEBUG=i2c,i2creg,lcd,regs,gpio,timer,aintc (or all),
#              THD74_GPIO_IN, THD74_TIMER_HZ (see qemu-machine/src).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
QEMU=${THD74_QEMU:-$ROOT/qemu-machine/qemu-src/build/qemu-system-arm}
B=$ROOT/emu/build
SECS=
[ -f "$B/flash.pristine.bin" ] || {
    echo "run_qemu.sh: $B/flash.pristine.bin is missing. It is built from YOUR OWN Kenwood V1.11 updater;" >&2
    echo "  the importer that does this is not in this repository yet (see README, 'Bring your own updater')." >&2
    exit 1; }
while [ $# -gt 0 ]; do
    case $1 in
    --fresh) cp "$B/flash.pristine.bin" "$B/flash.bin"; shift ;;
    --secs) SECS=$2; shift 2 ;;
    *) break ;;
    esac
done
[ -f "$B/flash.bin" ] || cp "$B/flash.pristine.bin" "$B/flash.bin"
set -- -M thd74 -drive "if=pflash,format=raw,file=$B/flash.bin" -no-reboot "$@"
if [ -n "$SECS" ]; then
    exec timeout --preserve-status -s INT "$SECS" "$QEMU" "$@"
fi
exec "$QEMU" "$@"
