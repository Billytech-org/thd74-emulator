#!/bin/sh
# SPDX-License-Identifier: MIT
# Regenerate the C674x 32-bit decode tables (qemu-machine/src/c674x_dec32.h, c674x_mn.h)
# from this project's own opcode table, emu/c6x/isa/c674x_opcodes.txt (written from TI's
# public instruction set guide SPRUFE8B). No TI software is needed; the headers are also
# in the repository, so this is only for changes to the opcode table.
#   tools/gen_tables.sh            write the headers
#   tools/gen_tables.sh --check    exit 1 if the headers differ from the opcode table
# To cross-check the table against your own TI dis6x:
#   CGT=/path/to/ti-cgt-c6000_8.5.0.LTS emu/c6x/check_isa.py
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
exec python3 "$ROOT/emu/c6x/gen_isa.py" "$@"
