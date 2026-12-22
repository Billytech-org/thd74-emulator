#!/bin/sh
# SPDX-License-Identifier: MIT
# Generate the C674x 32-bit decode tables (qemu-machine/src/c674x_dec32.h, c674x_mn.h)
# from YOUR OWN installation of TI's C6000 code generation tools (dis6x).
# The tables are not distributed with this repository: they are derived from dis6x output.
#   CGT=/path/to/ti-cgt-c6000_8.5.0.LTS tools/gen_tables.sh
# Writes emu/build/c6x/probe32.json (dis6x answers for every opcode pattern, ~12 MB, a few
# seconds) and then the two headers.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
: "${CGT:?set CGT to your TI C6000 code generation tools directory (it contains bin/dis6x)}"
[ -x "$CGT/bin/dis6x" ] || { echo "gen_tables.sh: $CGT/bin/dis6x not found" >&2; exit 1; }
W=$ROOT/emu/build/c6x
mkdir -p "$W"
cd "$W"
export CGT
PYTHONPATH=$ROOT/emu/c6x python3 "$ROOT/emu/c6x/probe32.py"
PYTHONPATH=$ROOT/emu/c6x python3 "$ROOT/emu/c6x/gen_dec32.py" "$ROOT/qemu-machine/src" | tail -3
echo "wrote $ROOT/qemu-machine/src/c674x_dec32.h and c674x_mn.h"
