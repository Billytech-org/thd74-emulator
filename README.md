# TH-D74 emulator

An emulator for the Kenwood TH-D74 handheld transceiver: a QEMU machine model of its TI OMAP-L138
(ARM926EJ-S application processor) with the board's peripherals, and a cycle-counting simulator of the
C674x DSP that runs the radio's own DSP program. It boots the radio's stock firmware to its normal
screens, takes key presses and PTT, and produces receive and transmit audio: as files, or live in the
browser front panel (speaker out, microphone in).

> **Status: pre-release.** This repository is being prepared for publication. The QEMU machine and the
> DSP simulator are complete enough to boot and operate stock firmware, the importer turns your own
> firmware updater into a flash image, the front panel (`emu/panel/`, a local web page: live LCD, keys,
> PTT, sound, microphone, our own artwork) is a first version. It builds on Linux (and WSL), and a
> native Windows installer is built on Linux too ([docs/INSTALL_WINDOWS.md](docs/INSTALL_WINDOWS.md)).
> Expect interfaces to change.

## Windows

Download `TH-D74-Emulator-Setup-VERSION.exe`, run it (per-user, no administrator rights, no WSL, no Python
to install), then open **TH-D74 Emulator** from the Start menu: it asks for your own Kenwood V1.11
updater, imports it and boots the radio in an Edge window. Details, the installer's pages and uninstalling:
[docs/INSTALL_WINDOWS.md](docs/INSTALL_WINDOWS.md).

## Getting your Kenwood updater

**This repository contains nothing from Kenwood**: no firmware, no updater, no artwork, no fonts, no
manuals, and we never distribute any of it. To run the emulator you need your own copy of Kenwood's
TH-D74 firmware updater, **version V1.11** (`TH-D74_V111_e.exe`), which you download yourself from
Kenwood's TH-D74 firmware update page, where Kenwood publishes it for owners of the radio. Accept
Kenwood's terms there; they apply to that file, not to this project.

The importer checks the file before it uses it. The stock V1.11 updater has this sha256:

    e49daee8e34b1fa59470c59a41b3c9e64cd043810f96b36f0992e725322e6582

Any other file is refused with a message: a later (or earlier) updater is named by its version, which
is not supported yet. The only exception is a FrankenVerter-patched V1.11 updater (mode 2 below).

    tools/thd74_import.py TH-D74_V111_e.exe

This decodes the firmware with our own decoder (Python standard library only, Linux or Windows) and
writes the flash image into **your data folder**, never into this repository: `$THD74_DATA`, by
default `~/.local/share/thd74-emulator` (Linux, WSL) or `%LOCALAPPDATA%\thd74-emulator` (Windows).
It then boots the image once, headless, for about 30 seconds (QEMU must be built, see
[docs/BUILD.md](docs/BUILD.md)). On that first boot the firmware writes its settings store for the
emulated model (a TH-D74A, model type 4), as a new radio does. The importer checks the store, then keeps
`images/stock/ready.bin` (what the panel runs; "Fresh copy" goes back to it) and `assembled.bin` (the
image before its first boot). `tools/thd74_import.py --list` shows what you have.

Never commit the updater, or anything made from it, to this repository. `.gitignore`,
`tools/release_check.sh` and the CI check refuse firmware-like files.

## Three ways to use it

1. **Stock**: Kenwood's own V1.11 firmware, unmodified, as the real radio runs it. Import the stock
   updater as above. The panel lists it as "Stock firmware (V1.11)".
2. **Patched (FrankenVerter)**: FrankenVerter's web wizard patches your own updater and gives you a new
   `.exe`. Import that one too, after the stock one (the stock image is the reference it is checked
   against):

       tools/thd74_import.py TH-D74_V111_FRANK.exe        # becomes "frank", label "Frank Mode"

   The importer accepts it only if it decodes, has exactly the stock segment list, passes the updater's
   own check values, and differs from stock only inside FrankenVerter's patch windows: the DSP program at
   FrankenVerter's stubs and in its module area (which must have been empty), the ARM program at short
   hook sites and in its erased code area (only over erased bytes, never in the header), and at most the
   power-on picture. Font and data segments must be unchanged. Run the multi-mode build in the emulator
   before you ever flash a radio.
3. **Build your own**: a FrankenVerter updater you built yourself (its `tools/mkupdaters.sh`) is
   imported the same way. Give it its own name and label so it sits beside the others, and pass your
   ARM patch manifest to check the ARM changes against its exact sites:

       tools/thd74_import.py --name custom --label "My build" \
           --manifest build/arm/patch/patch.json build/radio/TH-D74_V111_FRANK_B.exe

   You can also build the emulator itself from this source, change the machine, and test your work.

`emu/panel/panel.py` lists every imported image (stock, frank, your own) with its label;
`emu/run_qemu.sh` runs the stock one (`THD74_IMAGE=` another).

## What is here

| Path | What |
|---|---|
| `qemu-machine/src/` | the QEMU `thd74` machine: OMAP-L138 peripherals (interrupt controller, timers, I2C, EDMA, SPI, UART, RTC, USB, MMC/SD), the board (LCD, keypad controller, sub-MPU), the DSP subsystem and the C674x core |
| `qemu-machine/patches/` | two small patches to QEMU v11.1.1 (build wiring, a CFI flash write-buffer command) |
| `qemu-machine/setup.sh` | fetches QEMU v11.1.1, applies the patches, builds `qemu-system-arm` |
| `emu/` | run and drive the machine: `run_qemu.sh`, `hmp_run.py` (timed monitor scripts), `hmp_session.py` (a background session: keys, screenshots), `qmp_shot.py` |
| `emu/panel/` | the front panel: a local web server (`panel.py`) with a live LCD, keypad, PTT, the radio's speaker in the browser (WebAudio) and your microphone on PTT, drawn on our own front-panel art (`art/`, replaceable); a headless-Chromium test; a systemd user unit; Windows shortcuts for WSL. See [docs/PANEL.md](docs/PANEL.md) |
| `emu/c6x/` | stand-alone C674x simulator (`dsprun`, `c6xrun`, `c6xdis`), our own C674x opcode table (`isa/c674x_opcodes.txt`, from TI's public instruction set guide) and its generator `gen_isa.py`, and optional cross-checks against your own TI tools |
| `Makefile`, `docker/` | `make build`, `make test`, `make panel`, `make win64`, `make win64-installer`; Dockerfiles for the Linux build and the Windows cross-build, the Windows bundle and installer scripts. See [docs/BUILD.md](docs/BUILD.md) |
| `installer/windows/` | the NSIS script of the Windows installer and its "bring your own updater" page |
| `tools/` | `thd74_import.py` (your updater -> flash image, first boot), `sd_image.py` (a blank or filled microSD card image), `gen_tables.sh` (C674x decode tables from our own opcode table), `dsp_elf.py`, `source_bundle.sh` (the Windows installer's corresponding source), `release_check.sh` |
| `tests/` | host tests of the importer on synthetic updaters (`python3 tests/test_import.py`; no vendor files) |

See [docs/BUILD.md](docs/BUILD.md) to build it and [RELEASE_MANIFEST.md](RELEASE_MANIFEST.md) for what is
in this repository and what is deliberately not.

## Licence

* Our own code and documentation: **MIT** ([LICENSE](LICENSE)).
* The QEMU machine model and the C674x/DSP code (`qemu-machine/src/`, `emu/c6x/*.c`) and the QEMU build
  patch: **GPL-2.0-or-later**, because they compile into QEMU. The flash patch keeps QEMU's
  **LGPL-2.1-or-later** for the file it changes.
* QEMU itself (GPL-2.0) is fetched by the build, not included in this repository. The Windows installer
  does include binaries (QEMU, MinGW-w64 DLLs, CPython); it lists each with its licence in
  `THIRD_PARTY\README.txt` and offers their complete source in `SOURCE.txt` (see [NOTICE](NOTICE)).

Every source file carries an SPDX tag; [NOTICE](NOTICE) has the details.

## Not affiliated

Kenwood and TH-D74 are trademarks of JVCKENWOOD Corporation, used here only to name the radio this
software emulates. This project is not affiliated with, endorsed by or sponsored by JVCKENWOOD
Corporation or Texas Instruments.
