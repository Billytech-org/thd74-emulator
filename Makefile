# SPDX-License-Identifier: MIT
# TH-D74 emulator: top-level build.
#   make            = make build
#   make build      qemu-system-arm with the thd74 machine, and the DSP tools (dsprun, c6xrun, c6xdis)
#   make test       checks that need nothing from TI or Kenwood; with CGT=... also the 12 DSP
#                   tests (TI-compiled programs on the simulator against gcc) and the decode
#                   table cross-check against dis6x
#   make panel      start the browser front panel (http://127.0.0.1:6074/)
#   make win64      cross-build qemu-system-arm.exe for Windows (needs a MinGW-w64 toolchain
#                   with glib and pixman, see docs/BUILD.md)
#   make win64-installer   the Windows installer emu/build/win64/TH-D74-Emulator-Setup-VERSION.exe
#                   (after make win64; needs makensis, unzip, rpm; downloads the CPython embeddable
#                   package, pinned by SHA-256), see docs/INSTALL_WINDOWS.md
#   make source-bundle     the installer's corresponding source in one .tar.xz (after win64-installer)
#   make tables     regenerate qemu-machine/src/c674x_dec32.h and c674x_mn.h from
#                   emu/c6x/isa/c674x_opcodes.txt
#   make clean      remove emu/build (the QEMU tree stays; rm -rf qemu-machine/qemu-src for that)
# Variables: JOBS (ninja parallelism), CC, CGT (your TI C6000 code generation tools),
# QEMU_FROM (see qemu-machine/setup.sh).

CC      ?= cc
PYTHON  ?= python3
SRC     := qemu-machine/src
QEMU_SRC ?= $(CURDIR)/qemu-machine/qemu-src
QEMU    := $(QEMU_SRC)/build/qemu-system-arm
B       := emu/build/c6x
CFLAGS  ?= -O2
C6X_CFLAGS = $(CFLAGS) -Wall -Wno-unused-function -Wno-unused-parameter -Wno-unused-label -I$(SRC)
C6X_DEPS := $(wildcard $(SRC)/c674x* $(SRC)/c6x_dsp*)

export QEMU_SRC JOBS QEMU_FROM

.PHONY: all build qemu dsp test test-tables test-import test-qemu test-dsp panel win64 win64-installer \
        source-bundle tables clean

all: build

build: qemu dsp

qemu:
	@if [ -x "$(QEMU)" ]; then qemu-machine/setup.sh build; else qemu-machine/setup.sh; fi

dsp: $(B)/dsprun $(B)/c6xrun $(B)/c6xdis

$(B)/dsprun: emu/c6x/dsprun.c $(C6X_DEPS)
	@mkdir -p $(B)
	$(CC) $(C6X_CFLAGS) -o $@ emu/c6x/dsprun.c $(SRC)/c6x_dsp.c $(SRC)/c674x.c -lm

$(B)/c6xrun: emu/c6x/c6xrun.c $(C6X_DEPS)
	@mkdir -p $(B)
	$(CC) $(C6X_CFLAGS) -o $@ emu/c6x/c6xrun.c $(SRC)/c674x.c -lm

$(B)/c6xdis: emu/c6x/c6xdis.c $(C6X_DEPS)
	@mkdir -p $(B)
	$(CC) $(C6X_CFLAGS) -o $@ emu/c6x/c6xdis.c $(SRC)/c674x.c -lm

test: test-tables test-import test-qemu test-dsp

# the shipped decode tables are what the opcode table generates
test-tables:
	$(PYTHON) emu/c6x/gen_isa.py --check

# the updater importer, on synthetic updaters (no vendor file, no QEMU)
test-import:
	$(PYTHON) tests/test_import.py

# the machine is in the binary and starts (no firmware needed for this)
test-qemu: qemu
	$(QEMU) -M help | grep -q '^thd74 ' && echo "PASS qemu-system-arm lists -M thd74"
	$(QEMU) -M thd74,help >/dev/null && echo "PASS -M thd74 instantiates its options"

test-dsp: dsp
	@if [ -n "$(CGT)" ]; then \
	    CGT="$(CGT)" sh emu/c6x/run_tests.sh && CGT="$(CGT)" $(PYTHON) emu/c6x/check_isa.py; \
	else \
	    echo "SKIP DSP tests and dis6x cross-check: set CGT to your TI C6000 code generation tools"; \
	fi

panel: qemu
	THD74_QEMU=$(QEMU) $(PYTHON) emu/panel/panel.py

win64:
	QEMU_CROSS=x86_64-w64-mingw32- qemu-machine/setup.sh

VERSION ?= 0.1.1
export VERSION
win64-installer:
	sh docker/win64-installer.sh emu/build/win64

source-bundle:
	sh tools/source_bundle.sh emu/build/win64

tables:
	$(PYTHON) emu/c6x/gen_isa.py

clean:
	rm -rf emu/build
