#!/bin/sh
# SPDX-License-Identifier: MIT
# Run the stock TH-D74 firmware on the QEMU thd74 machine.
#   emu/run_qemu.sh [--fresh] [--secs N] [extra qemu args...]
# Runs a working copy, emu/build/flash.bin, of an image made by tools/thd74_import.py from your own updater:
# $THD74_IMAGE, default the imported stock image (<data folder>/images/stock/ready.bin).
# --fresh   start from a new copy of that image (settings as after its first boot)
# --secs N  stop after N seconds (default: run until killed)
# Environment: THD74_DEBUG=i2c,i2creg,lcd,regs,gpio,timer,aintc (or all),
#              THD74_GPIO_IN, THD74_TIMER_HZ (see qemu-machine/src).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
QEMU=${THD74_QEMU:-$ROOT/qemu-machine/qemu-src/build/qemu-system-arm}
B=$ROOT/emu/build
DATA=${THD74_DATA:-${XDG_DATA_HOME:-$HOME/.local/share}/thd74-emulator}
IMAGE=${THD74_IMAGE:-$DATA/images/stock/ready.bin}
SECS=
[ -f "$IMAGE" ] || {
    echo "run_qemu.sh: $IMAGE is missing. Import YOUR OWN Kenwood V1.11 updater first:" >&2
    echo "  tools/thd74_import.py TH-D74_V111_e.exe   (see README, 'Getting your Kenwood updater')" >&2
    exit 1; }
mkdir -p "$B"
while [ $# -gt 0 ]; do
    case $1 in
    --fresh) cp "$IMAGE" "$B/flash.bin"; shift ;;
    --secs) SECS=$2; shift 2 ;;
    *) break ;;
    esac
done
[ -f "$B/flash.bin" ] || cp "$IMAGE" "$B/flash.bin"
set -- -M thd74 -drive "if=pflash,format=raw,file=$B/flash.bin" -no-reboot "$@"
if [ -n "$SECS" ]; then
    exec timeout --preserve-status -s INT "$SECS" "$QEMU" "$@"
fi
exec "$QEMU" "$@"
