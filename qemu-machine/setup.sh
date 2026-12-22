#!/bin/sh
# SPDX-License-Identifier: MIT
# Build qemu-system-arm with the TH-D74 machine (-M thd74).
#   qemu-machine/setup.sh          fetch QEMU v11.1.1, patch, configure, build
#   qemu-machine/setup.sh build    rebuild only
#
# Environment (all optional):
#   QEMU_SRC        where the QEMU tree lives / is created (default qemu-machine/qemu-src)
#   QEMU_FROM       an existing QEMU v11.1.1 source tree or tarball (.tar.xz/.tar.gz/.tar.bz2)
#                   to copy instead of cloning from gitlab.com
#   QEMU_GIT        clone URL (default https://gitlab.com/qemu-project/qemu.git)
#   JOBS            ninja parallelism (default: ninja's own)
# Needs: git, a C compiler, python3 (>= 3.9), ninja, pkg-config, glib-2.0 development files.
# QEMU's configure installs its own meson from the bundled wheel.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${QEMU_SRC:-$HERE/qemu-src}
QEMU_TAG=v11.1.1
QEMU_GIT=${QEMU_GIT:-https://gitlab.com/qemu-project/qemu.git}
FILES="thd74.c thd74.h omapl138_aintc.c omapl138_timer.c omapl138_i2c.c omapl138_edma.c omapl138_spi.c
       omapl138_uart.c thd74_dsp.c thd74_submpu.c thd74_ic730.c omapl138_rtc.c omapl138_usb.c omapl138_mmcsd.c
       c6x_dsp.c c6x_dsp.h c674x.c c674x.h c674x_compact.c.inc c674x_disasm.c.inc c674x_exec.c.inc"
# Generated from TI's dis6x output; not distributed (licence question). See docs/BUILD.md.
GENERATED="c674x_dec32.h c674x_mn.h"

command -v ninja >/dev/null || { echo "setup.sh: ninja not found (install ninja-build)" >&2; exit 1; }
for g in $GENERATED; do
    if [ ! -f "$HERE/src/$g" ]; then
        echo "setup.sh: qemu-machine/src/$g is missing." >&2
        echo "  It is generated from TI's dis6x and is not shipped. Generate it with your own TI C6000" >&2
        echo "  code generation tools: CGT=/path/to/ti-cgt-c6000_8.5.0.LTS tools/gen_tables.sh" >&2
        exit 1
    fi
done

if [ "${1:-}" != build ]; then
    if [ ! -d "$SRC" ]; then
        if [ -n "${QEMU_FROM:-}" ]; then
            mkdir -p "$SRC"
            if [ -d "$QEMU_FROM" ]; then
                cp -a "$QEMU_FROM/." "$SRC/"
            else
                tar -xf "$QEMU_FROM" -C "$SRC" --strip-components=1
            fi
        else
            git clone --depth 1 --branch "$QEMU_TAG" "$QEMU_GIT" "$SRC"
        fi
    fi
    for pt in "$HERE"/patches/*.patch; do          # skipped if already applied
        if patch -p1 -d "$SRC" --dry-run -s -f < "$pt" >/dev/null 2>&1; then
            patch -p1 -d "$SRC" -s -f < "$pt"
        fi
    done
    for f in $FILES $GENERATED; do
        ln -sf "$HERE/src/$f" "$SRC/hw/arm/$f"
    done
    mkdir -p "$SRC/build"
    (cd "$SRC/build" && ../configure --target-list=arm-softmmu --disable-werror \
        --disable-docs > "$SRC/build/configure.log" 2>&1) || {
        echo "setup.sh: configure failed, see $SRC/build/configure.log" >&2; tail -20 "$SRC/build/configure.log" >&2; exit 1; }
fi
cd "$SRC/build" && ninja ${JOBS:+-j "$JOBS"} qemu-system-arm
echo "built $SRC/build/qemu-system-arm"
