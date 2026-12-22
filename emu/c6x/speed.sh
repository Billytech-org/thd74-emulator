#!/bin/sh
# SPDX-License-Identifier: MIT
# Time the C674x simulator on the stock DSP program, built the way QEMU builds it.
#   emu/c6x/speed.sh [SRC]     SRC: the qemu-machine/src to build (default this tree's)
# Runs dsprun for 6 simulated seconds (boot, then idle bands) three times and prints the
# fastest wall time. QEMU compiles with -ftrivial-auto-var-init=zero and
# -fstack-protector-strong, which change what is fast (chapter 19), so they are used here.
set -e
cd "$(dirname "$0")"
S=${1:-../../qemu-machine/src}
B=../build/c6x
mkdir -p $B
gcc -O2 -ftrivial-auto-var-init=zero -fstack-protector-strong -I"$S" -o $B/dsprun_speed \
    dsprun.c "$S"/c6x_dsp.c "$S"/c674x.c -lm
python3 - <<'EOF'
import subprocess, time
best = 1e9
for _ in range(3):
    t = time.time()
    subprocess.run(["../build/c6x/dsprun_speed", "-s", "6", "../build/dsp/dsp.elf"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    best = min(best, time.time() - t)
print(f"6.0 s of DSP time in {best:.2f} s wall ({6 / best:.2f}x real time), "
      f"host load {open('/proc/loadavg').read().split()[0]}")
EOF
