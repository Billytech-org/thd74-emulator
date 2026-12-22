# TH-D74 emulator

An emulator for the Kenwood TH-D74 handheld transceiver: a QEMU machine model of its TI OMAP-L138
(ARM926EJ-S application processor) with the board's peripherals, and a cycle-counting simulator of the
C674x DSP that runs the radio's own DSP program. It boots the radio's stock firmware to its normal
screens, takes key presses and PTT, and produces receive and transmit audio: as files, or live in the
browser front panel (speaker out, microphone in).

> **Status: pre-release.** This repository is being prepared for publication. The QEMU machine and the
> DSP simulator are complete enough to boot and operate stock firmware, but the importer that turns
> your own firmware updater into a flash image is not in this repository yet, the front panel
> (`emu/panel/`, a local web page: live LCD, keys, PTT, sound, microphone, our own artwork) is a first
> version, and only a Linux (or WSL) build is documented. Expect
> interfaces to change.

## Bring your own Kenwood updater

**This repository contains nothing from Kenwood**: no firmware, no updater, no artwork, no fonts, no
manuals. To run the emulator you need your own, legally obtained copy of Kenwood's TH-D74 firmware
updater, **version V1.11**, as Kenwood publishes it for owners of the radio. The emulator reads it on
your machine. Never commit it, or anything extracted from it, to this repository; `tools/release_check.sh`
and the CI check refuse firmware-like files.

## Three ways to use it (planned)

1. **Stock**: run Kenwood's own V1.11 firmware, unmodified, as the real radio would.
2. **Patched (FrankenVerter)**: apply the FrankenVerter patch set to your own firmware and run the
   multi-mode build in the emulator before you ever flash a radio.
3. **Build your own**: build the emulator from this source, change the machine or the firmware patches,
   and test your own work.

## What is here

| Path | What |
|---|---|
| `qemu-machine/src/` | the QEMU `thd74` machine: OMAP-L138 peripherals (interrupt controller, timers, I2C, EDMA, SPI, UART, RTC, USB, MMC/SD), the board (LCD, keypad controller, sub-MPU), the DSP subsystem and the C674x core |
| `qemu-machine/patches/` | two small patches to QEMU v11.1.1 (build wiring, a CFI flash write-buffer command) |
| `qemu-machine/setup.sh` | fetches QEMU v11.1.1, applies the patches, builds `qemu-system-arm` |
| `emu/` | run and drive the machine: `run_qemu.sh`, `hmp_run.py` (timed monitor scripts), `hmp_session.py` (a background session: keys, screenshots), `qmp_shot.py` |
| `emu/panel/` | the front panel: a local web server (`panel.py`) with a live LCD, keypad, PTT, the radio's speaker in the browser (WebAudio) and your microphone on PTT, drawn on our own front-panel art (`art/`, replaceable); a headless-Chromium test; a systemd user unit; Windows shortcuts for WSL. See [docs/PANEL.md](docs/PANEL.md) |
| `emu/c6x/` | stand-alone C674x simulator (`dsprun`, `c6xrun`, `c6xdis`) and its cross-checks against TI's tools |
| `tools/` | `gen_tables.sh` (C674x decode tables from your TI compiler), `dsp_elf.py`, `release_check.sh` |

See [docs/BUILD.md](docs/BUILD.md) to build it and [RELEASE_MANIFEST.md](RELEASE_MANIFEST.md) for what is
in this repository and what is deliberately not.

## Licence

* Our own code and documentation: **MIT** ([LICENSE](LICENSE)).
* The QEMU machine model and the C674x/DSP code (`qemu-machine/src/`, `emu/c6x/*.c`) and the QEMU build
  patch: **GPL-2.0-or-later**, because they compile into QEMU. The flash patch keeps QEMU's
  **LGPL-2.1-or-later** for the file it changes.
* QEMU itself (GPL-2.0) is fetched by the build, not included.

Every source file carries an SPDX tag; [NOTICE](NOTICE) has the details.

## Not affiliated

Kenwood and TH-D74 are trademarks of JVCKENWOOD Corporation, used here only to name the radio this
software emulates. This project is not affiliated with, endorsed by or sponsored by JVCKENWOOD
Corporation or Texas Instruments.
