# Building the TH-D74 emulator

## Linux (Debian 12 / Ubuntu 22.04 or later)

### 1. Packages

    sudo apt install git build-essential python3 python3-venv ninja-build pkg-config \
        libglib2.0-dev libpixman-1-dev flex bison python3-pil

QEMU's `configure` installs its own copy of meson from the wheel bundled with QEMU, so meson need not
be installed. `python3-pil` (Pillow) is only for the screenshot helpers in `emu/`.

### 2. The C674x decode tables (needs your own TI C6000 compiler)

Two headers, `qemu-machine/src/c674x_dec32.h` and `c674x_mn.h`, are generated from TI's C6000
disassembler `dis6x` and are **not distributed** (see NOTICE). Install the TI C6000 code generation
tools (tested: 8.5.0.LTS, Linux) from TI, then:

    CGT=/path/to/ti-cgt-c6000_8.5.0.LTS tools/gen_tables.sh

This takes a few seconds. `qemu-machine/setup.sh` stops with a message if the headers are missing.
The same `CGT` lets `emu/c6x/run_tests.sh` cross-check the simulator against TI-compiled test programs.

### 3. QEMU with the `thd74` machine

    qemu-machine/setup.sh

This clones QEMU v11.1.1 into `qemu-machine/qemu-src` (about 200 MB), applies `qemu-machine/patches/`,
links the machine files into `hw/arm/`, configures an `arm-softmmu` build and builds
`qemu-machine/qemu-src/build/qemu-system-arm`. QEMU's configure may download its meson subprojects
(dtc, keycodemapdb, berkeley-softfloat-3, berkeley-testfloat-3) the first time.

Options (environment variables):

* `QEMU_FROM=/path/to/qemu-11.1.1.tar.xz` (or a source directory): use that instead of cloning.
* `QEMU_SRC=/elsewhere`: put the QEMU tree somewhere else.
* `JOBS=N`: ninja parallelism.

`qemu-machine/setup.sh build` rebuilds after you change a machine file.

### 4. The DSP simulator (optional)

    cd emu/c6x && S=../../qemu-machine/src && mkdir -p ../build/c6x
    gcc -O2 -I$S -o ../build/c6x/dsprun dsprun.c $S/c6x_dsp.c $S/c674x.c -lm

### 5. A flash image from your own updater

**Not yet in this repository.** The importer that turns your own Kenwood V1.11 updater into
`emu/build/flash.pristine.bin` is being rewritten for publication. Until then `emu/run_qemu.sh` stops
with a message.

### 6. Run

    emu/run_qemu.sh --fresh             # QEMU window shows the LCD
    emu/hmp_session.py start /tmp/s --flash emu/build/flash.pristine.bin -- -display none
    emu/hmp_session.py keys /tmp/s MENU ENT
    emu/hmp_session.py shot /tmp/s lcd.png
    emu/hmp_session.py stop /tmp/s

`emu/hmp_session.py` stops only the QEMU process it started (by PID). If you also run other QEMU
instances on the same machine, give this one its own gdb port (`--gdb PORT`) rather than QEMU's default
`-s` (1234).

### 7. Front panel (browser)

    emu/panel/panel.py                  # then open http://127.0.0.1:6074/

A small local web server (Python standard library only, bound to 127.0.0.1) that starts and stops QEMU with
a flash image, shows the LCD live, and has the radio's keys as buttons and keyboard shortcuts (PTT and power
are press-and-hold). Images are `emu/build/flash.<name>.bin` or `--image NAME=PATH`; each runs on its own
working copy under `~/.local/state/thd74-panel/`, so settings survive a restart ("Fresh copy" discards them).
Put a raw FAT32 card image at `~/.local/state/thd74-panel/card.img` (or `--card`) to insert a microSD card;
without one the radio reports a mount error at boot. `emu/panel/install-wsl.sh` installs it as a systemd user
service; `emu/panel/windows/install.ps1` adds Desktop shortcuts that start it in WSL and open it in an Edge
app window. Press **Sound** to hear the radio's speaker and **Mic** to transmit your voice while PTT is held;
the artwork is `emu/panel/art/` and can be replaced with your own. Details, the skin format and the test
(`emu/panel/panel_test.py`) are in [PANEL.md](PANEL.md).

## Windows

TODO (milestone E6): a Windows build and installer. Planned from the start; not documented yet.
