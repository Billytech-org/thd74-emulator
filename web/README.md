# TH-D7x web engine (work in progress)

The TH-D74 machine of this repository (`qemu-machine/src`, unchanged) running without QEMU, so that it can run in
a browser tab with the visitor's own firmware image:

| Path | What |
|---|---|
| `core/` | our own ARM926EJ-S interpreter (ARMv5TE, ARM + Thumb, MMU, cp15, exceptions, WFI) |
| `shim/` | a small single-threaded implementation of the QEMU device API the machine sources use (QOM-lite, qdev/sysbus, memory regions with a flat view and page maps, timers on a virtual clock, chardev, I2C, console, input, loader), an AMD CFI-02 NOR flash with Write-to-Buffer, an SD bus (empty slot for now) |
| `shim/include/` | stub headers at QEMU's include paths, so the machine sources compile as they are |
| `lite/` | `thd7x-lite`, the native runner (`make -C web/lite`), and `engine.c`, the wasm exports |
| `engine/` | `worker.js` (the page/engine contract below), `build.py` (wasm + one worker file + a plain test page), `test.html` |
| `tests/` | lock-step tests against qemu-system-arm, the Node WASI runner, the Chromium test |

GPL-2.0-or-later, like the machine sources it runs. Nothing from Kenwood is in here: you bring the flash image.

## Build

    make -C web/lite                         # native: web/lite/thd7x-lite
    pip install --user ziglang==0.13.0       # newer zig fails on old kernels
    python3 web/engine/build.py              # web/engine/dist/thd7x-worker.js, thd7x-test.html

## Run (native)

    web/lite/thd7x-lite FLASH.bin -t 18 -n 4 -o lcd.ppm -e 15.5:/machine/ic730:tap:0x32

Runs 18 s of virtual time (4 ns per instruction), holds the power key from 0.5 s to 2.5 s as the desktop panel
does (`-P`: don't), taps MENU at 15.5 s and writes the LCD as a PPM. `-e T:PATH:PROP:VALUE` is any `qom-set`
the desktop panel uses (keys `/machine/ic730 tap|down|up CODE`, `/machine/gpio in0 WORD`, `/machine/gpio encoder N`).
`-w FILE` saves the flash afterwards. `-I` turns the idle hint off.

## Idle hint

The V1.11 firmware's idle task polls instead of waiting for an interrupt. When the CPU takes the idle loop's
back-branch (0xC00A8358 -> 0xC00A8312) it sleeps as on WFI and virtual time jumps to the next timer. The hint is
armed only if the code at both addresses is the V1.11 code. Frames with and without it are pixel-identical.

## Page / engine contract (worker)

Messages in: `{t:'load', image:ArrayBuffer, settings?:ArrayBuffer, dsp?:bool}` (`dsp:true` runs the DSP
simulator: sound, but slower, see below), `{t:'key', k, down}` (k: MODE MENU AB F MONI
UP DOWN LEFT RIGHT ENT 0-9 STAR HASH MHZ MARK), `{t:'encoder', steps}`, `{t:'ptt', down}`, `{t:'power', down}`,
`{t:'pause'}`, `{t:'resume'}`, `{t:'save'}`, `{t:'speed', max}`. Accepted but not acted on yet: `volume`, `rx`, `mic`.

Messages out: `{t:'ready'}`, `{t:'frame', w:240, h:180, rgb:Uint8Array(w*h*3)}` (sent when the picture changed),
`{t:'audio', rate:48000, pcm:Int16Array}` (the speaker, behind the radio's volume and speaker gate; only with
`dsp:true`), `{t:'stat', speed, vtime, idle, insns, frames, tx, off, dirty}` (twice a second; `speed` = virtual/wall time
the engine could run at; `dirty` = the firmware wrote to its flash since the last stat), `{t:'saved', settings}`,
`{t:'error', text}`.

Decisions of this version:
* `settings` is the whole 32 MiB flash as the firmware left it (its settings store lives in the flash). Give it
  back as `settings` with `load` and the radio comes up as it was; without it the engine starts from `image`.
  (A smaller settings blob, only the store's sectors, is a later refinement.)
* After `load` the worker runs 0.5 s, then holds the power key for 2 s (as the desktop panel does), then paces
  virtual time to wall time in 16 ms ticks; `speed:{max:true}` runs flat out.
* The RTC starts at the page's local time.
* One image per worker: for another image, start a new worker.

## Measured (stock TH-D74 V1.11, this version)

* Native (x86-64, busy shared host): 4.07x real time over a boot plus menu run (18 s virtual in 4.4 s).
* WASI under Node 22: 2.75x real time for the same run, frames identical to native.
* Chromium (headless, from `file://`, strict CSP with `'wasm-unsafe-eval'`): ready 4.8 s after the file is
  picked, real time kept, 6.4x headroom on the idle main screen. Main screen and MENU look as on QEMU (29 of 43,200
  pixels differ in a time-dependent status indicator).
* With the DSP simulator (`dsp:true`) in Chromium: 0.28x real time paced, 0.57x flat out; the key beep arrives
  (natively the DSP keeps up with virtual time at 7 % load, 0.55x real time overall). The DSP simulator is the
  next thing to make faster; until then the DSP is off by default and the UI runs at real time.
