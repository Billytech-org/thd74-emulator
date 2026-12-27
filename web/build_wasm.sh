#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Build thd7x-lite for WebAssembly (wasm32-wasi) with zig 0.13.0 (pip install ziglang==0.13.0).
#   web/build_wasm.sh [OUTDIR]      -> OUTDIR/thd7x-lite.wasm (WASI command; see tests/node_wasi_run.mjs)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$HERE/build}
M=$HERE/../qemu-machine/src
CC="python3 -m ziglang cc -target wasm32-wasi"
CFLAGS="-O2 -std=gnu11 -DTHD7X_LITE -D_WASI_EMULATED_SIGNAL -DNO_FN -I$HERE/shim/include -I$M"
mkdir -p "$OUT/obj"
for f in "$HERE"/lite/main.c "$HERE"/core/arm926.c "$HERE"/shim/*.c "$M"/omapl138_*.c "$M"/thd74*.c "$M"/c6x_dsp.c "$M"/c674x.c; do
    $CC $CFLAGS -c "$f" -o "$OUT/obj/$(basename "$f" .c).o"
done
$CC -O2 "$OUT"/obj/*.o -o "$OUT/thd7x-lite.wasm" -lm
ls -l "$OUT/thd7x-lite.wasm"
