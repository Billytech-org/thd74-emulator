<!-- SPDX-License-Identifier: MIT -->
# Front panel

    emu/panel/panel.py                  # then open http://127.0.0.1:6074/

`emu/panel/panel.py` is a small local web server (Python standard library only, bound to 127.0.0.1) that
starts the `thd74` QEMU machine with a flash image and serves a page with the radio on it: the live LCD, every
key, PTT, the power key, the volume knob, the speaker and the microphone. Build and image set-up are in
[BUILD.md](BUILD.md), section 7.

## Keys

The panel is laid out like the radio's front: antenna top left and the knob top right; the LCD with MIC
under its lower right corner; under it MODE (top) and MENU (bottom) left of the 4-way cursor ring with ENT in
its centre, A/B (top) and F (bottom) right of it; the 3 x 4 keypad; the speaker grille at the bottom. PTT and
MONI are on the left side, the power key on the right side. Every key carries its labels as on the radio:
a keypad key the digit and its letters at left, the second function (small, reached with **F** then the key,
as on the radio) above the main function at right; MODE, MENU and A/B their second functions DIGITAL, LOW
and DUAL; F the key-lock symbol (hold F). The corner letters A-D are drawn where the radio has them.

Click (or touch) a key; hold it for a long press. Keyboard: `0`-`9` `*` `#`, arrows, `Enter` = ENT,
`D` = MODE, `M`/`Esc` = MENU, `B` = A/B, `F`, `O` = MONI, `Space` = PTT (hold), `P` = power (hold),
`+`/`-` = volume knob, `]`/`[` = tuning knob. The volume knob on top also turns with the mouse wheel or by dragging up and down; it
is the radio's own volume control (ADC CH3, 0-200), so the DSP applies it. The **tuning knob** is the smaller cap
standing on it: mouse wheel (one notch = one detent; up = clockwise), drag left/right (12 px per detent), the
arrow keys while it has focus, or `]` (clockwise) and `[`. It is the radio's encoder (ENC1 = GP6[10], ENC2 =
GP6[11], service manual CN707): the page sends `POST /api/encoder {"steps": N}`, `panel.py` passes it on as
`qom-set /machine/gpio encoder N`, and QEMU plays the detents as quadrature cycles (5 ms per phase, ENC2
leading = clockwise, at most 64 queued), so the firmware steps the frequency (or a menu) as on the radio.
On the stock V1.11 main screen one detent is one 10 kHz step of the selected band (144.000 -> 144.030 for +3,
143.970 for -3). The LED at the top left lights
while the radio transmits.

| Key | Matrix code | Key | Matrix code | Key | Matrix code |
|---|---|---|---|---|---|
| MODE | 0x33 | MENU | 0x32 | A/B | 0x31 |
| F | 0x30 | MONI | 0x04 | ENT | 0x14 |
| up / down | 0x43 / 0x42 | left / right | 0x41 / 0x40 | 1 / 2 / 3 | 0x03 / 0x13 / 0x23 |
| 4 / 5 / 6 | 0x02 / 0x12 / 0x22 | 7 / 8 / 9 | 0x01 / 0x11 / 0x21 | * / 0 / # | 0x00 / 0x10 / 0x20 |

(the keypad controller's codes, `qemu-machine/src/thd74_ic730.c`; PTT and power are GPIO inputs).

## Sound

Press **Sound** in the tool bar (browsers start audio only after a click). The page then plays what the radio's
loudspeaker would play:

* **Source**: the DSP's speaker output, McASP serializer AXR1 slot 0 (`audio-out` channel 0). It is taken
  behind the radio's own volume (the DSP applies the knob) and its own speaker gate: QEMU runs with
  `-global thd74-dsp.audio-out-gate=on`, which zeroes the channel while the firmware keeps the AF amplifier
  off or muted (GPIOs AFBS = GP7[14], SPMI = GP0[0]). A closed squelch is therefore exact silence, not noise.
* **Transport**: `qom-set /machine/dsp audio-out` names a FIFO that `panel.py` reads (on Windows, and with
  `--audio tcp` anywhere, `tcp:127.0.0.1:PORT`: QEMU's DSP thread connects to a listener of `panel.py` and
  streams over the socket the same way). A FIFO makes the DSP
  stream instead of record: it writes 64-frame blocks (1.3 ms) without ever blocking, and drops a block if the
  reader is behind, so a slow browser can never stall the emulator. `GET /api/audio` sends the channel as
  chunked s16le mono 48 kHz (`?ch=1` gives the transmit modulation, `?ch=2` the Bluetooth headset output).
* **Playback**: an AudioWorklet jitter buffer plays the samples exactly as the DSP produced them (no
  resampling: the AudioContext runs at 48 kHz). It starts after 60 ms of audio and keeps at most
  prebuffer + 150 ms queued, dropping the oldest audio beyond that, so latency stays bounded.
* **Mute and page volume** are a gain node after the player; the meter next to them shows the level (its
  tooltip shows the buffer depth and underruns).

**Speed.** The DSP is a cycle-counting C674x simulator. When the host cannot run it in real time, it makes
fewer than 48000 samples a second; the player then runs dry and rebuffers, and each underrun raises the
prebuffer (up to 200 ms: fewer, longer gaps instead of crackle; it steps back down after 10 s without one).
The status line shows `sound 0.60x` when that happens. Measured on a busy 16-thread build host (two other
emulators running): FM receive at 0.59-0.6x, FM transmit at 0.85x; a quiet machine is faster.

**Latency** (tone into the DSP -> sample in the page's WebAudio graph, measured by `panel_test.py`): 128-182 ms
at 0.6x with the prebuffer grown to 200 ms, plus the audio device's output latency (30 ms in headless
Chromium). At real-time speed the prebuffer stays at 60 ms.

## Microphone

Press **Mic** (the browser asks for permission; 127.0.0.1 counts as a secure origin), then hold PTT and talk.
An AudioWorklet cuts the microphone into 20 ms s16le blocks at 48 kHz; the page POSTs them to `/api/mic`, one
request at a time, only while PTT is held on the page. `panel.py` writes them into a second FIFO (Windows / `--audio tcp`: a second TCP connection, with 8 KB
buffers on both ends) that QEMU
reads as live `audio-in` (an `audio-in` FIFO is read as data arrives and plays silence while empty). The DSP
input is McASP AXR0 slot 0, the radio's microphone during transmit. Outside transmit the same input is band A's
FM detector, so `panel.py` takes mic audio only while PTT is down and throws away what the DSP has not read
when PTT is released. The pipe holds at most about 170 ms; when the DSP runs slower than real time the excess
is dropped rather than queued.

Echo cancellation, noise suppression and automatic gain are switched off, so the radio's own mic processing
gets the raw signal. Speak at a normal level: a test tone at -10 dBFS already drives the transmit limiter.

## Artwork and skins

The page draws the radio from `emu/panel/art/layout.json`:

| Field | Meaning |
|---|---|
| `art`, `width`, `height` | the image (PNG, SVG, JPG or WebP in the art folder) and its size in pixels |
| `lcd` | `x`, `y`, `w`, `h`: where the live 240x180 LCD goes (any size; it is scaled) |
| `keys[]` | `key` (MENU AB F MODE MONI UP DOWN LEFT RIGHT ENT 0-9 STAR HASH PTT POWER), `x`, `y`, `w`, `h` hit area, `shape` (`rect`, `round`, `arrow`, `side`: only the press highlight), `label`, optional `sub` (main function: the key is drawn as a keypad key, `label` and `letters` at left, `small` over `sub` at right), `small` (second function, small), `letters`, `size` (font size in art pixels), `title` |
| `knob` | the volume knob's area, `min`, `max`, start `value` |
| `led` | optional: `x`, `y`, `w`, `h` of the LED, lit while transmitting |
| `labels[]` | text the page draws on the art: `text`, centre `x`, `y`, `size`, `color`, `weight`, `spacing` (em) |
| `colors` | `label`, `sub`, `small`, `letters`, `press` (the pressed-key glow) |

Everything is placed in percent of the art size, so the radio scales with the window and labels stay sharp
at any size. The built-in art (`panel.svg`) is our own drawing, made by `emu/panel/art/build_art.py`, which
writes `panel.svg` and `layout.json` from one set of coordinates. It contains no text: every label is drawn
by the page.

**Your own skin**: draw the front panel without any text (keys as blank caps), put the image in
`emu/panel/art/` (or a folder of your own passed with `--art DIR`), set `art`, `width` and `height` in
`layout.json` and move the `lcd`, `keys` and `knob` rectangles onto your drawing. A folder given with `--art`
needs only what it changes: missing `layout.json` or art files are taken from the built-in skin. `theme.css`
(loaded after the page's styles) can restyle anything; `art/panel.js` runs after the page is built
(`window.thd74`, `window.thd74audio`). Fonts must be files in the art folder: the page loads nothing from
other sites. No manufacturer logos or product photos in a skin you publish.

## Windows, first run, idle exit

On Windows `panel.py` talks to QEMU over its stdin/stdout (`--monitor stdio`) and streams audio over TCP
(`--audio tcp`); both work on Linux too, and `panel_test.py --panel-arg=--audio=tcp
--panel-arg=--monitor=stdio` tests them (13/13 there as with FIFOs). With no image imported the page shows an
**import page** (also **Import...** in the tool bar): the chosen updater is POSTed to `/api/import`
(`application/octet-stream` with an `X-Updater-Name` header, so another site cannot send it without a CORS
preflight) and `tools/thd74_import.py` runs on it in the server; `/api/state` reports its progress
(`importer`). `--idle-exit SECS` (the Windows launcher passes 20) ends the server and its QEMU when no page
has held `/api/presence` (an EventSource) open for that long. `--make-card` creates a blank 4 GiB card image
if there is none. On Windows QEMU runs in a job object of the server, so it ends with it.
See [INSTALL_WINDOWS.md](INSTALL_WINDOWS.md).

## Tuning knob test

    emu/encoder_test.py [--flash IMAGE] [--qemu QEMU]

No browser: starts its own QEMU on a copy of the image (default the imported stock one), waits for the main
screen and turns the encoder with `qom-set`: +3 detents change the screen, -3 bring the start back exactly,
-3 more give a third screen, +3 the start again, and `qom-get /machine/gpio encoder` reads 0 afterwards (no
detent left unplayed). Stops only the QEMU it started. Result, stock V1.11 image, 2026-12-24: 6/6.

## Security

The server binds to 127.0.0.1 only. It refuses requests whose `Host` is not `127.0.0.1:PORT` or
`localhost:PORT` (DNS rebinding) and whose `Origin` is another site, and takes JSON commands only with
`Content-Type: application/json` (so a page elsewhere cannot send them without a CORS preflight, which is not
answered). `--test-hooks` adds `/api/test` (ADC values, an `audio-in` file, a read-only memory peek) for the
test below; do not use it otherwise.

## Test

    emu/panel/import_test.py                                     # stand-in QEMU, synthetic updaters
    emu/panel/import_test.py --qemu QEMU --updater A.exe --updater B.exe --expect frank,stock

The import page in headless Chromium, on a temporary data folder (deleted after): an invalid file is
refused in plain words; each import shows its steps in order (decode percentage, first-boot seconds and
countdown), the bar grows, the page never stands still for more than 3 s, the Import button is off while it
runs; then the image is selected and started (with a real QEMU: it boots), the list holds every image, and
Delete removes one.

    emu/panel/panel_test.py --image stock=PATH/flash.bin --card PATH/card.img [--shots DIR]

Starts its own `panel.py` and QEMU in a temporary folder and drives the page in headless Chromium (Playwright;
`--chromium PATH`, default `chromium` on `PATH`). It checks that the art and every key load; that a MENU click
and the Esc key change the LCD; that the layout follows the radio's front (knob, side keys, MODE / MENU |
cursor ring + ENT | A/B / F, keypad order and every key's labels) and that a press in the middle of every
key's hit area holds that key's matrix code in the keypad controller (22 keys); that PTT held puts the radio in transmit and, without the microphone, leaves
the transmit modulation silent; then, after a click on **Sound**, it opens band A's squelch (ADC CH6 = 0x20),
plays a gapless test melody (700/1000/1300/1600 Hz) into band A's FM detector and records what reaches the
page's WebAudio graph (a tap after the mute/volume gain):

* correlation with the melody through the standard 750 us FM de-emphasis, per played stretch: r > 0.9;
* latency from the DSP input to the graph, plus output latency: < 300 ms;
* the volume knob at 64 is quieter than at 128 (the DSP's own volume curve: about -25 dB);
* Mute gives silence; a closed squelch (CH6 = 0x60) gives exact silence (speaker gate);
* **Mic** with Chromium's fake capture device playing the melody, PTT held: the melody appears on the DSP's
  transmit modulation output (`/api/audio?ch=1`), median r > 0.9 over 40 ms windows (windows, because when the
  DSP runs slower than real time some mic blocks are dropped);
* no request leaves 127.0.0.1, and the page logs no errors.

Results on the build host (DSP at 0.57-0.6x), stock firmware and a FrankenVerter build alike: 13/13 passed
(15/15 with the layout and key-matrix checks of 0.1.2, stock, all 22 keys also in the firmware's held-key table;
16/16 with the tuning-knob check, stock, 2026-12-24);
sound r = 0.957-0.962 (0.90-0.915 against the raw melody), latency 128-168 ms + 30 ms output, volume 64 =
-25.6 to -26.6 dB, squelch closed and Mute peak 0, mic median r = 0.986-0.988.
