#!/bin/sh
# SPDX-License-Identifier: MIT
# Build c6xdis/c6xrun and check the C674x executor against the host:
# each test is compiled with TI cl6x (at -O0 and -O3) and run on c6xrun,
# and compiled with gcc and run natively; the outputs must match.
#   run_tests.sh [test ...]      (default: all tests/t*.c)
set -e
cd "$(dirname "$0")"
CGT=${CGT:?set CGT to your TI C6000 code generation tools, e.g. CGT=/opt/ti-cgt-c6000_8.5.0.LTS}
SRC=../../qemu-machine/src
B=../build/c6x
mkdir -p $B/t
CF="-O2 -Wall -Wno-unused-function -Wno-unused-parameter -Wno-unused-label -I$SRC"
gcc $CF -o $B/c6xdis c6xdis.c $SRC/c674x.c -lm
gcc $CF -o $B/c6xrun c6xrun.c $SRC/c674x.c -lm

tests=${*:-$(cd tests && ls t*.c | sed 's/\.c$//')}
fail=0
for t in $tests; do
    gcc -O1 -w -o $B/t/${t}_host tests/$t.c -lm
    $B/t/${t}_host > $B/t/$t.host
    for o in 0 3; do
        $CGT/bin/cl6x -mv6740 --abi=eabi --c99 -O$o -q --include_path=$CGT/include \
            -fr=$B/t -fs=$B/t tests/$t.c -z -i$CGT/lib -l rts6740_elf.lib tests/lnk.cmd \
            -o $B/t/$t.O$o.out -m $B/t/$t.O$o.map >/dev/null
        timeout 300 $B/c6xrun $B/t/$t.O$o.out > $B/t/$t.O$o.emu 2>$B/t/$t.O$o.stats || true
        if cmp -s $B/t/$t.host $B/t/$t.O$o.emu; then
            echo "PASS $t -O$o  $(grep -o '[0-9]* cycles' $B/t/$t.O$o.stats | head -1)"
        else
            echo "FAIL $t -O$o"; diff $B/t/$t.host $B/t/$t.O$o.emu | head -6; fail=1
        fi
    done
done
exit $fail
