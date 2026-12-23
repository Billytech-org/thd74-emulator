# Release manifest

This repository was built from the development repository using an **allow-list**: each file
below was picked and copied one at a time. No directory was copied whole. Anything not listed here was
left out on purpose. The history starts fresh, and every commit is by
`TH-D74 emulator contributors <noreply@invalid>`.

## Included

| Path | Why | Changed on the way in |
|---|---|---|
| `qemu-machine/src/thd74.c`, `thd74.h` | the `thd74` QEMU machine: memory map, board registers, GPIO, LCD | SPDX GPL-2.0-or-later added |
| `qemu-machine/src/omapl138_{aintc,timer,i2c,edma,spi,uart,rtc,usb,mmcsd}.c` | OMAP-L138 peripheral models, written from TI's public SoC reference manual | SPDX GPL-2.0-or-later added |
| `qemu-machine/src/thd74_{dsp,submpu,ic730}.c` | DSP subsystem bridge, sub-MPU and keypad controller models | SPDX GPL-2.0-or-later added |
| `qemu-machine/src/c674x.c`, `c674x.h`, `c674x_{compact,disasm,exec}.c.inc`, `c6x_dsp.c`, `c6x_dsp.h` | C674x DSP core and DSP subsystem, shared by QEMU and the stand-alone simulator | none (already GPL-2.0-or-later) |
| `qemu-machine/patches/hw-arm-build.patch` | adds the machine to QEMU's Kconfig/meson | SPDX preamble line (ignored by `patch`/`git apply`) |
| `qemu-machine/patches/pflash-cfi02-write-buffer.patch` | CFI flash write-buffer command the firmware uses | SPDX preamble line, LGPL-2.1-or-later like the file it changes |
| `qemu-machine/setup.sh` | builds QEMU v11.1.1 with the machine | made portable: no host-specific tool path, `QEMU_FROM`/`QEMU_SRC`/`QEMU_GIT`/`JOBS`, checks for ninja and for the generated tables, uses `patch` instead of `git apply` (works on a tarball) |
| `emu/run_qemu.sh` | start the machine on a flash image | `THD74_QEMU` override; runs a working copy of the imported image (`THD74_IMAGE`, default the stock one) instead of calling the unpublished flash builder |
| `emu/hmp_run.py`, `emu/hmp_session.py`, `emu/qmp_shot.py` | drive the machine through QEMU's monitor (timed scripts, a background session with keys and screenshots) | SPDX MIT added |
| `emu/panel/` (`panel.py`, `panel_test.py`, `static/`, `art/`, `thd74-panel.service`, `install-wsl.sh`, `windows/*.ps1`) | front panel: live LCD, keypad, PTT, speaker sound and microphone, our own front-panel art (`art/build_art.py` draws `panel.svg` and `layout.json`; no vendor material); headless-Chromium test; WSL service and Windows shortcuts | new (MIT) |
| `docs/PANEL.md` | front panel: sound, microphone, skins, test | new (MIT) |
| `emu/c6x/dsprun.c`, `c6xrun.c`, `c6xdis.c` | stand-alone C674x/DSP simulator, test runner, disassembler | SPDX added to `c6xdis.c` |
| `emu/c6x/oracle.py`, `probe32.py`, `gen_dec32.py`, `check_compact.py`, `check_dis.py` | generate the decode tables from, and cross-check the decoder against, the user's own TI `dis6x` | `oracle.py` takes `CGT` from the environment instead of a host path |
| `emu/c6x/run_tests.sh`, `speed.sh`, `tests/*` (6 C tests, intrinsics shim, linker command file) | simulator tests: each test compiled with TI `cl6x` and with gcc, outputs must match | `run_tests.sh` requires `CGT` instead of a host path |
| `tools/dsp_elf.py` | wraps the user's extracted DSP segment in an ELF for TI's tools and `dsprun` | SPDX MIT added |
| `tools/thd74_import.py` | new (MIT): the user's own V1.11 updater -> flash image. Checks the sha256, decodes with our own decoder (written for this repository from our own format notes; FrankenVerter's decoder is by the same author and was the reference, no third-party code), verifies FrankenVerter-patched updaters against the stock image and FrankenVerter's patch windows, runs the first boot headless. Writes only into the user's data folder | new |
| `tests/test_import.py`, `tests/fixture_updater.py` | new (MIT): importer tests on synthetic updaters (pseudo-random bytes in the V1.11 segment layout); no vendor bytes, no fixture files committed | new |
| `tools/gen_tables.sh` | new: regenerates `c674x_dec32.h`/`c674x_mn.h` from a user-installed TI CGT | new |
| `tools/release_check.sh`, `.github/workflows/release-check.yml` | new: privacy, size and firmware check, plus gitleaks, in CI | new |
| `README.md`, `docs/BUILD.md`, `NOTICE`, `LICENSE`, `LICENSES/*`, `.gitignore`, this file | new | new |

Some code comments still name development notes ("chapter 19") or tools that are not included here;
those references do not resolve in this repository.

## Excluded, and why

| What | Why |
|---|---|
| Kenwood updater art (`emu/kenwood/`), all firmware (updater `.exe`/`.zip`/`.chm`, readme, raw and extracted segments, the firmware vault) | Kenwood copyright; users supply their own updater |
| Journey screenshots (about 3,750 PNGs of the Kenwood UI and fonts), journey chapters and `raw/` dumps | Kenwood UI/firmware content and development history; the owner keeps them for the website, not for this source repository |
| Session transcripts and logs, `emu/build`, `emu/run` | private working material; build output |
| `research/` (third-party GPLv3 updater tool, I/Q captures), `research_notes/`, `research_thirdparty/`, `reports/`, `manuals/`, `ghidra/` | third-party code and documents, radio captures, firmware disassembly databases |
| Generated C674x tables `c674x_dec32.h`, `c674x_mn.h`, `emu/c6x/probe32.json`, `emu/c6x/sigs32.txt` | derived from TI `dis6x` output; licence question open (see below). The headers can be regenerated with `tools/gen_tables.sh` (output checked byte-identical to the development copies). `sigs32.txt` is an analysis listing that nothing in the build reads |
| `tools/extract_updater.py` | imports a third-party GPLv3 decoder. Replaced by `tools/thd74_import.py` (own decoder) |
| `tools/build_flash.py` | contains a firmware banner string copied from Kenwood's updater. Replaced by `tools/thd74_import.py`, which decodes those 32 bytes from the user's updater (they are the updater's own last segment, written at flash 0x200040, and part of the FIRMWARE check value CB) |
| `emu/stock_lcd.py`, `emu/boot_probe.py`, `emu/fw_tail_probe.py`, `emu/getter_uses.py`, `tools/` analysis scripts (address and string cross-references, blob decoders, disassemblers, profilers) | firmware reverse-engineering aids, not needed to run the emulator; several print or embed firmware content |
| `emu/m2*.sh`, `emu/m3*.sh`, `emu/key_check.py`, `emu/frank/`, `emu/apps/`, `emu/Makefile`, `emu/test_app.py`, the signal generators and CAT/GPS/APRS/D-STAR helpers, `emu/settings_*`, `emu/sd_image.py` | gate scripts and helpers tied to development fixtures and FrankenVerter test data; candidates for E5 after review |
| `emu/laptop/`, `emu/README.md`, `emu/index.html` | a private bench machine's service setup |
| `tools/kw_fetch.py`, `tools/billybook_sync.py`, `tools/export_transcripts.py`, `tools/termshot.py`, `tools/fwgit`, `tools/d74cat.py`, `tools/catwatch.py` | vendor download fetcher, private wiki and transcript tooling, a real-radio CAT tool, the private firmware vault |
| `hotspot-backups/` | live network credentials |
| `docs/` (audit, correspondence, stock-boot notes, release plan), `CLAUDE.md`, `.claude/` | internal notes, AI-session rules, correspondence, firmware analysis |
| Maintainer identity: call sign, radio ids, host names, network addresses, account names, e-mail | privacy. `tools/release_check.sh` fails on them (the list is kept outside the repository) |

## Open legal questions

1. **TI dis6x-derived tables.** The decode tables are generated from TI `dis6x` output (TI C6000 CGT 8.5.0).
   They are facts about the published C674x instruction encoding, but until the CGT licence's terms on
   tool output are read, they are not shipped. Users regenerate them with their own CGT. Moving to a
   table built from TI's public instruction-set guide (SPRUFE8B) alone would remove the dependency.
2. **Kenwood-specific facts in code.** The machine model and comments name firmware addresses, register
   values and behaviour observed by running the firmware (interoperability facts, no copied code or data).
   Review this before E8.
3. **USB IDs.** `omapl138_usb.c` presents the radio's USB vendor/product IDs so the firmware's own driver
   enumerates. These are interoperability values, not material copied from the firmware.
4. **The flash importer.** Settled: it decodes the user's updater with our own decoder and embeds no firmware
   byte or string. It carries facts needed to find and check the firmware: the stock updater's sha256 and that
   of the image it assembles to, the resource marker text (the product name the updater puts before its
   firmware resource), the segment addresses and sizes, and FrankenVerter's patch-window addresses.
