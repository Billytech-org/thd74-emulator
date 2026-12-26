<!-- SPDX-License-Identifier: MIT -->
# The TH-D74 emulator on Windows

`TH-D74-Emulator-Setup-VERSION.exe` installs the emulator natively on Windows 10 or 11 (64-bit): no WSL,
no Python to install, no administrator rights. It contains nothing from Kenwood: you bring your own copy of
Kenwood's TH-D74 firmware updater, version V1.11 (`TH-D74_V111_e.exe`, from Kenwood's TH-D74 firmware
update page).

## Install

Run the installer. It is per-user: it goes to `%LOCALAPPDATA%\Programs\TH-D74 Emulator` and needs no
administrator rights. The installer is not code-signed yet, so Windows SmartScreen may show "Windows
protected your PC": click **More info**, then **Run anyway**.

The pages, in order:

1. **Welcome.**
2. **Licence**: LICENSE (MIT), NOTICE (which parts are GPL-2.0-or-later and LGPL-2.1-or-later), the list
   of bundled third-party binaries with their licences, and the offer of their source code.
3. **Bring your own Kenwood updater**: nothing from Kenwood is included, the project is not affiliated
   with JVCKENWOOD, use at your own risk. Tick the box to go on.
4. **Components**: the emulator (required) and, optionally, two Desktop shortcuts.
5. **Folder**, then the files are copied (57 MB; the installer itself is 16 MB).
6. **Finish**: "Start the TH-D74 emulator" opens it right away.

| | |
|---|---|
| ![Welcome](img/win_setup_1_welcome.png) | ![Licence](img/win_setup_2_licence.png) |
| ![Bring your own updater](img/win_setup_3_byo.png) | ![Components](img/win_setup_4_components.png) |
| ![Folder](img/win_setup_5_folder.png) | ![Finish](img/win_setup_6_finish.png) |

(These six were rendered under Wine on the build machine, so the window frame looks plain; on Windows 11 the
pages are the same with Windows' own styling.)

The Start menu gets a **TH-D74 Emulator** folder with *TH-D74 Emulator*, *Import Kenwood updater* and
*Uninstall TH-D74 Emulator*; the Desktop gets the first two if you kept that component.

The same installation runs the **TH-D75** too (from 0.2.0): *TH-D75 Emulator* and *Import Kenwood TH-D75 updater*
in the same Start menu folder, *TH-D75 Emulator* on the Desktop. It takes Kenwood's TH-D75 V1.03 updater, the `.exe`
or the `.zip` it is downloaded in (stock, or patched by FrankenVerter), keeps its own images, and uses its own port.

Silent install, for scripts: `TH-D74-Emulator-Setup-VERSION.exe /S` (add `/NODESKTOP` to skip the
Desktop shortcuts, `/D=C:\some\folder` as the last argument for another folder).

## First run: import your updater

*TH-D74 Emulator* starts the front panel in the background and opens it in an Edge app window (its own
profile, under the data folder). With no image yet, the page shows **Import your Kenwood updater**: pick
`TH-D74_V111_e.exe`, press **Import**. The page sends the file to the panel on this computer
(127.0.0.1 only), and `tools\thd74_import.py` checks it, decodes the firmware with the project's own
decoder, and boots the image once headless for about 30 seconds so the firmware writes its settings. The
page shows each step as it runs (checking the file, decoding, building the image, the first boot with a
countdown, ready) and says which kind of updater it is. The updater is never run. Then the new image is
selected and the radio starts on its own.

Any valid V1.11 updater imports, in any order: Kenwood's stock one, one patched by FrankenVerter (its web
wizard or your own build; listed as "Frank Mode: <file name>"), or another modified V1.11 one (listed as
"Modified V1.11: <file name>"). A file that is not a V1.11 updater, or whose own check values are wrong,
is refused with the reason.

![The import page on first run (Windows 11, Edge)](img/win_import.png)

*Import Kenwood updater* (Start menu, or **Import...** in the panel's tool bar) imports another one later.
The image list in the tool bar switches between them. Importing a file of the same name again replaces its
image; **Delete** removes the selected one (its image and saved settings; your updater file is not touched).

## Using it

The panel is the same page as on Linux ([PANEL.md](PANEL.md)): live LCD, every key (mouse or keyboard),
PTT (hold Space), the volume knob, **Sound** for the radio's speaker and **Mic** to transmit your voice
while PTT is held (Edge asks for the microphone once).

Close the window to stop: the panel notices that no page is open, stops the emulator and exits about
20 seconds later. Nothing keeps running in the background (QEMU is in a Windows job object of the panel,
so it ends with the panel however the panel ends).

## Where things are

| What | Where |
|---|---|
| Program | `%LOCALAPPDATA%\Programs\TH-D74 Emulator` (`qemu\`, `python\`, `emu\panel\`, `tools\`, `THIRD_PARTY\`, `SOURCE.txt`) |
| Your data | `%LOCALAPPDATA%\thd74-emulator`: `images\<name>\` (made from your updater), `run\<name>\flash.bin` (the radio's working copy and its settings), `run\card.img` (a blank 4 GiB microSD card, sparse), `run\panel.log`, `edge-profile\` |

Set `THD74_DATA` to keep the data somewhere else.

## How it differs from Linux

On Linux the panel talks to QEMU over a unix-socket monitor and streams audio through FIFOs. Windows has no
FIFOs (and Python has no unix sockets there), so the Windows panel uses:

* the monitor on QEMU's own stdin/stdout (`-monitor stdio`): no port is opened, only the panel can use it;
* audio over two TCP connections that QEMU opens to the panel on 127.0.0.1 (`qom-set /machine/dsp
  audio-out tcp:127.0.0.1:PORT`, likewise `audio-in` for the microphone).

`panel.py --monitor stdio --audio tcp` selects the same on Linux; `emu/panel/panel_test.py
--panel-arg=--audio=tcp --panel-arg=--monitor=stdio` tests them there.

## Uninstall

Settings > Apps > Installed apps > *TH-D74 Emulator* > Uninstall (or *Uninstall TH-D74 Emulator* in the
Start menu). It stops the emulator if it runs, removes the program folder, the shortcuts and the Apps
entry, then asks whether to delete the data folder too (default: keep it; it holds the images made from
your updater). Silent: `Uninstall.exe /S` keeps the data, `Uninstall.exe /S /PURGE` deletes it.

## Building the installer

On Linux, after the Windows cross-build (`make win64`, see [BUILD.md](BUILD.md)):

    docker/win64-installer.sh out/win64

It stages `qemu-system-arm.exe` with its DLLs, cross-builds `dsprun.exe`, downloads the CPython embeddable
package (pinned by SHA-256), adds the panel and the importer, writes `THIRD_PARTY\` and `SOURCE.txt`, and
runs `makensis` (NSIS 3). The CI job `windows-installer` does the same in the Fedora image and also builds
the corresponding-source tarball (`tools/source_bundle.sh`).
