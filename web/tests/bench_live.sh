#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Live DSP benchmark: thd7x-lite, TH-D75, 10 s with the DSP simulator, a 1 kHz tone in from t=5 s,
# once with the squelch open (signal-level ADC set while the tone plays) and once closed.
# Prints host instructions (perf, whole process) and compares the speaker output with references.
#   sh web/tests/bench_live.sh READY75.bin TONE.raw OUTDIR [REF_OPEN.raw REF_CLOSED.raw]
# READY75.bin: a TH-D75 image after its first boot (outside the repository); TONE.raw: s16le 48 kHz mono.
set -e
IMG=$1 TONE=$2 OUT=$3 REFO=$4 REFC=$5
[ -n "$OUT" ] || { echo "usage: $0 READY75.bin TONE.raw OUTDIR [REF_OPEN.raw REF_CLOSED.raw]"; exit 2; }
HERE=$(cd "$(dirname "$0")/.." && pwd)
make -s -C "$HERE/lite"
mkdir -p "$OUT"
cp "$IMG" "$OUT/r75.bin"                       # the run writes the flash: work on a copy
for mode in open closed; do
    if [ $mode = open ]; then EV="-e 5:/machine/adc:ch6:0x20 -e 9:/machine/adc:ch6:0x80"; else EV=""; fi
    timeout 600 nice -n 5 perf stat -x, -e instructions:u -o "$OUT/perf_$mode.txt" \
        "$HERE/lite/thd7x-lite" "$OUT/r75.bin" -M thd75 -t 10 -g thd74-dsp.sim=on -o "$OUT/lcd_$mode.ppm" \
        -A "$TONE@5" $EV -S "$OUT/spk_$mode.raw" > "$OUT/log_$mode.txt" 2>&1
    cp "$IMG" "$OUT/r75.bin"
    n=$(grep instructions "$OUT/perf_$mode.txt" | cut -d, -f1)
    ref=$([ $mode = open ] && echo "$REFO" || echo "$REFC")
    same=""
    if [ -n "$ref" ]; then
        if cmp -s "$ref" "$OUT/spk_$mode.raw"; then same="speaker identical"; else same="SPEAKER DIFFERS"; fi
    fi
    echo "squelch $mode: $n host instructions $same"
done
rm -f "$OUT/r75.bin"
