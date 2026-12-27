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
| `importer/` | `thd7x_import.js`: the updater importer in plain JS (TH-D74 V1.11, TH-D75 V1.03; `.exe` or Kenwood's `.zip`) |
| `page/` | `backend.js` (answers the desktop panel page's HTTP requests inside the page: worker, importer, IndexedDB) and `build.py` (the one-file pages) |
| `tests/` | lock-step tests against qemu-system-arm, the Node WASI runner, the Chromium tests (`chromium_engine.py`, `chromium_page.py`), `importer_fixtures.mjs` (synthetic updaters) |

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
`{t:'pause'}`, `{t:'resume'}`, `{t:'save'}`, `{t:'speed', max}`, `{t:'volume', v}` (0..200, the knob's ADC channel 3 scaled to
0..255), `{t:'rx', pcm}` and `{t:'mic', pcm}` (Int16Array, 48 kHz mono, only with `dsp:true`: into the DSP's McASP0 AXR0 slot 0,
band A's FM detector output and the mic input while transmitting, as the desktop panel's mic; at most 2 s are queued; `rx`
also opens band A's squelch, ADC ch6 = 0x20, while it plays and closes it 0.2 s after the last sample). The page backend
offers `thd7xBackend.rx(pcm)`, forwards `/api/mic` (raw s16le) as `mic`, and reports the speaker level in
`state().audio.level`.
microSD card (optional): `load` with `card:{size?, chunks?}`: `size` in bytes (a power of 2, default 4 GiB), `chunks` =
`[[index, ArrayBuffer(65536)], ...]`, the card in 64 KB chunks as the page kept them; without chunks the worker makes a
blank FAT32 card (the layout of tools/sd_image.py, byte for byte). The card is sparse in the engine: chunks exist once
written. `saved` then carries `card: [[index, ArrayBuffer], ...]`, only the chunks written since the previous `save`
(the page keeps them in IndexedDB by index). Without `card` the slot is empty, as before.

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

## Both radios, one source (iteration 2)

`qemu-machine/src/thd74.c` registers two machines from one table (`Thd7xModel`): `-M thd74` and `-M thd75`. The TH-D75 project's
copies of the shared files (omapl138_*, c674x/c6x_dsp, sub-MPU) were compared with ours: they differed in names (thd75_*), in
log lines, and in a few D75 fixes, which are now in the one copy: the SPLOOP drain fix in `c674x_exec.c.inc`, EDMA/McASP log
lines in `c6x_dsp.c`, the SPI1 behaviour (log, ignore writes while disabled, and `rx-hold`, a qdev property the D75 machine
sets), the I2C log lines with the PC (`thd7x_pc()`), and the D75 sub-MPU additions (FM seek, the G-then-E transmit order; the
D74 order is unchanged). `thd75_dsp.c` was an older copy of `thd74_dsp.c` (no streams): the D75 machine uses `thd74_dsp.c`.
The DSP decoder table `c674x_dec32.h` stays ours (generated from our own ISA table); the D75 project's copy is generated
differently (from probing TI's tools) and has extra entries. The two have not been compared entry by entry; with ours, the
D75 DSP ran 8 s (native, DSP on) without a decoder message. Model differences: firmware header
(EX-4409 / EX-5210), SD_DET on GP8[10], the 0x6B I2C stub, SPI rx-hold. The TH-D74 runs the same instructions as before
(138159960 in 18 s virtual, same frame).

## One-file web emulators

    python3 web/engine/build.py && python3 web/page/build.py     # -> dist/th-d74-emulator.html, dist/th-d75-emulator.html

Each page is the desktop panel page (`emu/panel/static`, faces and themes from `emu/panel/art`) unchanged, with
`page/backend.js` in front of it: `fetch('/api/...')` and `fetch('/art/...')` are answered in the page. The visitor picks the
updater (stock or FrankenVerter, `.exe` or `.zip`); the importer runs in the page, the image and the radio's settings stay in
IndexedDB. CSP `connect-src 'none'`: nothing is uploaded. The TH-D74 first boot (the firmware writes its settings store, then
waits on its logo) runs flat out in the worker and then resets the radio; the TH-D75 does its own reset.
The tuning knob drives GP6[10]/[11] on both radios. The TH-D75 firmware counts both edges of ENC2, so there one detent is half a
quadrature cycle (the TH-D74 takes a full one); checked against UP/DOWN taps on a fresh V1.03 image: same LCD, one 5 kHz step per
detent. (The odd frequencies seen before, -93.7296 and the like, came from an old test image and happen with the keys too.)

Measured (Chromium headless, file://, busy 16-core host): import of the updater 6-7 s (D75 exe 43 MB, D74 zip); TH-D75 idle
main screen 7.1x real-time headroom (6.9x flat out); TH-D74 6.4x (iteration 1). Native: TH-D74 4.4-7.6x, TH-D75 3.9-4.3x
real time flat out.

Sound (iteration 3): add `?sound=1` to the page address (or set localStorage `thd7x-sound` to `1`). The engine then runs
the DSP simulator, and the worker gives it only the share of guest time the browser can afford (`e_set_dsp_share`, per
mille; the rest is given up as the threaded QEMU build does when the DSP is behind). The radio keeps real time; the sound
has gaps. `state.audio.rate` is the measured sample rate, which panel.js shows as "sound 0.46x". While the DSP is behind,
the worker runs its next slice at once (a MessageChannel message) instead of waiting for the 16 ms interval, so it can use
its whole thread, and the share aims at 1.05x headroom. Measured (Chromium headless, this host, `web/tests/chromium_sound.py`,
iteration 4): TH-D75 radio 1.00x real time, sound 0.46x, DSP share 46 %; TH-D74 1.00x, 0.48-0.49x, 49-50 % (iteration 3,
before the scheduling change: 0.95x, 0.38x / 0.42x). The same test plays a 1 kHz tone with `rx`: speaker RMS 0 before,
7447 (D75) / 9376 (D74) with it, 0 after. Natively: `THD7X_DSP_SHARE=500 web/lite/thd7x-lite ... -g thd74-dsp.sim=on`;
`-A FILE[@SECS]` plays s16le 48 kHz into the audio input from SECS on, `-S FILE` writes the speaker (s16le).

Why the DSP is slow: on a deterministic replay (`THD74_DSP_REC`, then `emu/build/c6x/dsprun -r`) of 4 s of idle FM the DSP
is busy 7.2 % of its 288 MHz (20.7 M cycles/s); the simulator takes about 370 host instructions per simulated cycle, spread
over the whole cycle model, which makes the DSP alone 0.85x real time natively and 0.53x in wasm (Node). A faster core
(execute packets translated once into pre-resolved operations) is the way to 1.0x. Iteration 4 measured that the pending-write
queue is not the cost: it holds 1-4 writes most cycles, and two other layouts (a ring of slots by due cycle; one ring sorted
by due) took 6-12 % MORE host instructions on the replay than the plain list, so both were dropped. With sound on, the
native lite engine spends about 84 % of its time in the DSP and 12 % in the ARM.

Iteration 5 (measured on the same replay, 4 s): of 54 M busy DSP cycles, 40 M are straight-line code outside SPLOOP with
1.28 instructions per packet (37.5 M packets hold one instruction); 14 M are SPLOOP cycles with 3.65 instructions each; 14 M
more `step()` calls were only the last cycle of a multi-cycle NOP. So the cost is per packet, not per instruction. A plain-code
loop in `c674x_run` (straight packets, packets across two fetch packets, NOP tails; anything else falls back to `step()`) and an
inlined `commit()`: 25.51 G -> 24.51 G host instructions (-4 %), host cycles -5 %, memory dumps identical, emu/c6x tests
PASS with identical cycle counts. Tried and dropped: a separate list for delay-0 writes (+5 % instructions), the fast ALU
forms inlined into the loop (no change). The core alone will not give 2x by such steps; the packet translation above is still
the way, and SPLOOP (a quarter of the busy cycles, all of the instructions-per-cycle) is where it pays most.

### A second worker for the DSP (experiment, lite build only)

The QEMU build already runs the DSP in a thread of its own, and everything it shares with the ARM is what `THD74_DSP_REC`
records: shared RAM (128 KiB), the DDR window of the DSP program (0xC2000000, 640 KiB), CHIPSIG events, a few device reads,
audio in/out. The replay shows how little crosses: 4.0 KB/s of window changes, 4 CHIPSIG events/s, 6 device reads in 9.7 s.
A second worker could therefore run the DSP without SharedArrayBuffer, with window diffs sent along with each CHIPSIG event and
every few ms. `THD7X_DSP_SPLIT_MS=P web/lite/thd7x-lite ...` models that in one process: the DSP works on its own copies of
the two windows, merged byte by byte (the side that changed a byte since the last merge wins) at every CHIPSIG event and every
P ms of DSP time; the statistics go to stderr. TH-D75 V1.03, DSP on, band A squelch opened and a 1 kHz tone from 14 s, 20 s:
P = 1, 5, 20 ms all work (speaker RMS 7455 / 7412 / 7412 with the tone, unsplit 7412, silent before), 0 merge conflicts,
157 bytes ARM->DSP and 3-12 KB DSP->ARM in 20 s. Outside the window the DSP wrote 28000 times to 0xC3D20000-0xC3D3FFFF and read
26 times at 0xC2A0xxxx / 0xC3B2xxxx: those pages must join the merged set (or the writes go by message) before a real split.
Expected gain: the DSP gets a whole thread instead of ~46 % of one (wasm DSP alone: ~0.62x real time in Node).

### The DSP in a second worker (iteration 6: the default with sound on)

With `dsp:true` the engine worker starts a second worker for the DSP (a copy of itself, from a blob of its own text:
`build.py` wraps the script in `thd7xWorker()`, because under file:// a worker may not start one from the page's blob URL).
No SharedArrayBuffer and no special headers. The ARM worker makes the machine with a remote DSP (`e_load(..., dsp = 2)`,
`thd74_dsp_lite_remote` in `thd74_dsp.c`); the DSP worker runs only the C674x and its megamodule devices (`e_dspw_*` in
`web/lite/engine.c`) on its own copies of four windows: shared RAM (128 KiB), the DSP program's DDR window (0xC2000000,
640 KiB) and the two DDR pages it reads (0xC2A00000, 0xC3B20000, 64 KiB each). One message is in flight at a time; the
ARM worker sends the next after its next 5 ms run slice:
* ARM -> DSP: `R` reset released (entry, CHIPSIG, L2 and the windows), `H` held in reset, `M` changed bytes of a window,
  `S`/`C` CHIPSIG bits the ARM set/cleared (in order), `X` the two device registers the DSP program reads (0x01C14128,
  0x01E26010), `T` the DSP cycle to run to (the ARM's virtual time) and the speaker gate.
* DSP -> ARM: `M` changed bytes, then `S`/`C`/`W` in order (CHIPSIG set/clear, a write outside the windows: the DSP writes
  0xC3D20000-0xC3D3FFFF about 1400 times a second), then `Q` (its cycle, cycles given up).
* The memory diffs go before the CHIPSIG writes of the same message, and a message is made when it is taken, so a mailbox is
  complete when its interrupt arrives. A byte both sides changed keeps the ARM's value (the later one in guest time).
* The DSP worker runs up to the ARM's time; more than 100 ms behind, it gives the excess up (as the threaded QEMU build).
  It posts its sound straight to the page; `rx`/`mic` go to it. `stat` adds `dspWorker` and `dspGivenMs`.
* `{t:'load', dsp:true, dspLocal:true}` keeps the DSP in the same worker (the iteration 3-5 way), also the fallback when a
  worker cannot start another.

Measured (this host, load 9-13): Node lock-step test (`web/tests/node_dsp2.mjs ENGINE.wasm READY.bin 17 2 tone.raw@14`),
TH-D75 V1.03, rx tone from 14 s: speaker RMS 0 / 7310 / 7455 (DSP in the same instance, mode 1: 0 / 7281 / 7455);
2332 messages in 12 s cost the DSP side 0.53 s of 20.9 s (2.5 %); the DSP itself ran at 0.57x real time. Chromium
(`chromium_sound.py`, 30 s): TH-D75 radio 1.004x real time, sound 0.47x (iteration 5: 0.33-0.43x), rx tone RMS 4670;
TH-D74 radio 0.987x, sound 0.50x (iteration 5: 0.23x), rx tone RMS 6431. The DSP core is now the only limit for 1.0x.
Tried this iteration and dropped: `-msimd128` (2 % on the DSP replay in Node, within noise); skipping `commit()` until the
earliest due cycle (+5 % host instructions on the replay).

### C674x packet cache (iteration 7)

`run_plain()` keeps a copy of each execute packet it issues (up to 4 instructions, stores last, and the address after it)
in a 16384-slot table indexed by pc (`C6xEPC`, flushed with the decode cache), so a packet that ran before costs one table
lookup instead of the fetch-packet walk. Each instruction carries a dispatch kind and its condition register from decode
(`C6xInsn.xk`, `ccr`): ALU forms of the fast path and loads/stores run inline (`exec_one()`, also for SPLOOP cycles), the
rest through `exec_insn()`. Memory after the 4 s DSP replay is identical; the C674x suite (cl6x -O0/-O3) passes with the
same cycle counts. Host instructions (perf, replay 4 s): 24.51 G -> 20.70 G (-16 %). Wasm replay (Node, 2 s): 16.91 G -> 14.72 G
host instructions (-13 %), 2.82-3.01 s -> 2.65-2.84 s. Node lock-step TH-D75 8 s, whole process: 104.3 G -> 97.1 G instructions; wall times on this host (load
10-17) vary by +-30 % between identical runs, so no wall-clock gain is claimed from them.
Tried and dropped: pending writes on a 32-slot timing wheel (+5 % host instructions); a separate queue for writes with no
delay slots (+5 %); a successor link between cached packets (the table lookup alone is cheaper); commit() skipped until the
earliest due cycle, again, now measured in wasm (+3 %).
Where the time goes now (wasm, D75 lock-step, DSP side): the run loop ~39 %, `commit()` ~17 %, SPLOOP cycles (`step()`)
~13 %, the instruction bodies ~28 %. The radio's DSP code issues mostly one-instruction packets; per busy cycle the
interpreter spends ~110 host instructions, so 1.0x needs a different execution model (packets translated into straight
code with register writes scheduled at translation time), not more of these tweaks.

### Iteration 8: where the DSP time goes, measured per path

A multi-cycle NOP is now skipped to its end in one go (its last cycle no longer costs a pass of the run loop): DSP replay
4 s 20.70 G -> 20.44 G host instructions (-1.3 %), wasm replay 2 s 14.72 G -> 14.49 G (-1.6 %); memory identical, C674x
suite identical. In the Node lock-step D75 run (8 s, rx tone from 4 s) the whole process stays at 107.5 G instructions either
way (same speaker output byte for byte), so this gives nothing measurable on the real workload.
Profile with `step()` and `run_plain()` kept out of line (perf, instructions, replay 2 s): SPLOOP cycles (`step()`) 41 %,
plain packets (`run_plain()`) 30 %, loads/stores 14 %, `exec_insn()` 5 %, NOP skipping 5 %. That is ~590 host instructions
per SPLOOP cycle (6.9 M cycles) and ~150 per plain packet (21.3 M); roughly 80-100 host instructions per DSP instruction
on both paths. Only 2.7 M of the 19.8 M fast ALU results per 2 s have no delay slots outside SPLOOP: the pending-write queue is
fed mostly by loads, multiplies and float operations.
Tried and dropped (memory identical in each case, all slower): zero-delay results written straight to the register when no
other instruction of the packet reads it (+11 %, too few hits); a 16-bucket wheel with a register mask per due cycle
(+5 % even with everything inlined: queue scan of ~4.5 entries is cheap, the bucket bookkeeping in pend() is not);
packet-cache tags in a separate small array (+1 % instructions, cycles within noise); commit() leaving the entries
before the first due one in place (+2 %). Profile-guided optimisation was not possible (no llvm-profdata on this host).
Native determinism: two runs of thd7x-lite (D75, DSP simulator, 10 s) give identical speaker output and LCD; the speaker
output is also identical to iteration 7's core. The LCD differs from a run a minute later only in the clock digits.
Reference point: this host is a Xeon D-1541 (2.1 GHz, Broadwell) at load 10-17; the native replay (4 s) took 4.0-9.6 s of wall time here, i.e. ~0.4-1.0x real
time. A current desktop core is typically 2-3x faster single-threaded, so sound near 1.0x on a visitor's desktop is
plausible but NOT measured.

Later in iteration 8, the benchmark itself: the 4 s DSP replay is NOT representative of the live radio. In the Node
lock-step TH-D75 run the DSP side spends 30 % of the whole process in `run_plain()`, 13 % in `step()` and only 4 % in
SPLOOP kernels, and an `exec_insn()` histogram (build with `-DMNSTAT`, `MNSTAT_OUT=file`) showed ADDSP/MPYSP (22 M each
per 10 s) going through the slow path: 5-8 instruction float packets did not fit the 4-instruction packet cache.
The benchmark for the live workload is now thd7x-lite itself (deterministic; whole process, perf instructions):
`thd7x-lite r75.bin -M thd75 -t 10 -g thd74-dsp.sim=on -A tone.raw@5 -S spk.raw` (r75.bin = a ready TH-D75 image).
Changes kept (speaker output byte-identical to iteration 7 each time, replay memory identical, C674x suite identical):
- SPLOOP kernel cycles in `run_kernel()`: steady state only (no fetch, no reload, every instruction of the stage loaded and
  inside its iterations), the stage's issue list built once per loop: replay 20.44 -> 19.72 G, wasm replay 14.48 -> 13.79 G.
- packet cache holds up to 8 instructions (C6X_EPC_MAX 8): lite D75 10 s 72.54 -> 69.32 G.
- NOP, MVK, MVKH dispatched inline: 69.32 -> 68.74 G.
Lite D75 10 s, whole process (ARM + DSP; the DSP is ~60 %): 73.27 G (iteration 7) -> 68.74 G (-6 %).
Tried on the live benchmark and dropped: a 16-bucket wheel with per-bucket entry lists (72.0 G), commit() skipped until
the earliest due cycle (71.8 G), packet-cache tags in a separate array (69.4 G, cycles within noise). Every extra line in
pend()/commit() costs more than it saves at ~4.5 pending entries.
Chromium (pages rebuilt from 14b311f, load 8-12): sound D74 0.62x, D75 0.55x; the iteration 7 D75 page back to back on the
same host: 0.53x. The gain is real in instruction counts but within the noise of wall-clock sound speed here.

### Iteration 9: the benchmark with the squelch open, a RAM page table

The live benchmark of iteration 8 (`-A tone.raw@5` alone) never opened the squelch: the tone went into the DSP but the
radio saw no signal, so the speaker stayed silent and the receive audio path did not run. The Node lock-step test opens it
by setting the signal-level ADC (`/machine/adc ch6 = 0x20`) while the tone plays; thd7x-lite does the same with timed
events. The benchmark to use from now on (the speaker shows the tone at RMS 7453 from t=5 s to t=9 s):

    thd7x-lite r75.bin -M thd75 -t 10 -g thd74-dsp.sim=on -A tone.raw@5 \
        -e 5:/machine/adc:ch6:0x20 -e 9:/machine/adc:ch6:0x80 -S spk.raw

With a signal the DSP does ~20 % more work: 313 M DSP instructions in 137 M packets per 10 s (squelch closed: 258 M / 121 M);
the DSP is still idle 92 % of its 2.78 G cycles. Whole process: 79.87 G host instructions (squelch closed: 68.78 G).

Profiling build option `-DPCSTAT` (`PCSTAT_OUT=file`): execute packets per DSP address plus the DSP's counters at exit.
Findings: no polling loop (the hottest block is control code with calls, 1.2 M passes per 10 s); 22.4 M cycles per 10 s go
through the general `step()` (12.4 % of the process), of which 12.1 M are SPLOOP loading cycles (first iteration) and 6.1 M
drain cycles with program fetch; `run_kernel()` takes only the steady state. That is the next target.

Kept: a 64 KB page table for the DSP's RAM ranges (`pg[]`, built in `c674x_init()`, pages wholly inside one range; anything
else takes the old lookup). Squelch open 79.87 -> 79.25 G, squelch closed 68.78 -> 68.22 G, DSP replay 19.63 -> 19.42 G;
speaker output byte-identical in both benchmarks, replay memory identical, C674x suite identical.
Tried and dropped (speaker identical, slower): delay-0 writes in their own batch beside the general queue (72.0 G squelch
closed), the same with the general queue kept sorted by due cycle (72.0 G); the out-of-line `pend()` and `wr32()` cost more
than the scan they save. `-O3` for the wasm build: zig cc gives the same module as `-O2`.
microSD card in the web engine: `web/shim` drives can be sparse (64 KB chunks made on first write, a dirty flag per
chunk); the engine exports `e_card_new/e_card_nchunk/e_card_chunk/e_card_mark/e_card_take_dirty`; the worker formats a
blank card and returns written chunks with `saved` (contract above); thd7x-lite `-c CARD` loads a card sparse and
`-C OUT` writes it back at exit. Tested: `node web/tests/node_card.mjs READY.bin 25` (the worker in Node with stub worker
globals) PASS for the TH-D74 V1.11 and TH-D75 V1.03 images: the radio creates its folder on the blank card, `save` returns
9 chunks, a second `save` none, the saved chunks load into a new worker; thd7x-lite with a 4 GiB card shows the SD icon.
The pages have the card on by default (as a radio with a card in it): `web/page/backend.js` keeps it in IndexedDB
(the same database, version 1, store `images`: records `{id: "d74/card/INDEX", card, data}` without a `radio` field, so
image lists skip them and pages from before the card still open the database; one card per radio, kept when an image is
reset or deleted) and saves the chunks with the settings; `?card=0` in the address (or localStorage `thd7x-card` = 0) leaves the slot
empty. The worker's `stat.dirty` now also means "the radio wrote to its card". chromium_page.py checks that the card is
kept (9 chunks after the first boot on both radios).
Script: `sh web/tests/bench_live.sh READY75.bin TONE.raw OUTDIR [REF_OPEN.raw REF_CLOSED.raw]` runs both benchmarks on a
copy of the image and compares the speaker output (79.25 G open, 68.21 G closed at this commit).
Also tried and dropped: `run_loading()`, step()'s sequence specialised for SPLOOP loading cycles (same fetch, issue order
and buffer bookkeeping; speaker identical in both benchmarks). It took 6.3 M of the 12.1 M loading cycles (the rest are
SPMASK/SPKERNEL packets and NOP cycles) and the total still went up: 80.34 G inlined, 80.52 G out of line. In those cycles
step() costs what the instructions cost, not its general checks.
Pages rebuilt at a938d2c (th-d74 sha256 02f92119d91aec85..., th-d75 970be315ab378c7f...) and tested: chromium_page.py d74
(stock V1.11), d75 (stock V1.03 zip) and d75 (FrankenVerter V1.03, kind 'frank') PASS, each with the card kept (9 chunks);
chromium_sound.py d74 PASS (radio 1.003x, sound 0.32x, rx tone RMS 6910) and d75 PASS (radio 0.995x, sound 0.50x, rx tone
RMS 4607) at host load 16-20 (other jobs). The iteration 8 D74 page back to back under the same load: radio 0.998x, sound
0.29x. Sound numbers here follow the host's load, not the code. The card first went into a new store (database version 2); changed to
records in the existing store so that a rollback to an older page still opens the database. Final pages (built at the
commit after 0950a19): th-d74 sha256 d1ebfbc9121b84d6..., th-d75 0e7b4d3948f4e72b...; chromium_page.py d74, d75 stock and
d75 FrankenVerter PASS (card kept, database still version 1); `web/tests/chromium_rollback.py NEW OLD UPDATER WORKDIR` PASS
with the iteration 8 D74 page as OLD (it lists and starts the image; the new page finds its card again).

### Iteration 10: microSD card export / import / erase in the web pages

`web/page/backend.js` (the page side; the engine and the worker are unchanged, worker sha256 9800d83c4f5ff93a... as in
iteration 9) now gives the page these calls, for a button in panel.js (faces lane) to use:
- `thd7xBackend.cardDownload(name?)`: saves the card as `th-d74-microsd.img` / `th-d75-microsd.img`, a 4 GiB raw image
  (MBR, FAT32 partition at 4 MiB): write it to a real card with any image writer, or mount it. `cardExport()` returns the
  same as a Blob: the stored 64 KB chunks plus one shared zero chunk, so it costs no memory beyond the chunks (export of a
  fresh card 6-13 s in headless Chromium here). A running radio is asked to save first and the export waits until the
  chunks are in IndexedDB (without that, an export right after the radio wrote its folder missed it: found by the test).
- `thd7xBackend.cardImport(File|Blob)`: a raw card image up to 4 GiB (a smaller one sits at the start of the 4 GiB card)
  replaces this radio's card; read 4 MiB at a time, only chunks that are not all zero are stored (4 GiB in 6-10 s here).
  A running radio is stopped and started again on the new card. Refused with a clear text: not whole 512-byte sectors,
  no 55 AA signature in the first sector, bigger than 4 GiB. Progress and the outcome in `state().card`
  (`{on, size, busy, what, fraction, error, done}`).
- `thd7xBackend.cardErase()`: the card goes; the next start makes a blank one. `cardChunkCount()` for tests.
The desktop needs none of this: its card is the file RUN/card.img (`panel.py --make-card`), the same raw format, so a card
exported from the web page can be used as the desktop's card.img and back.
Tests: `web/tests/chromium_card.py d74|d75 UPDATER OUTDIR` (export refused before any card; the radio's card exported as
4 GiB with the radio's folder KENWOOD/ in the FAT32 root directory; export equal to the stored chunks; erase; the exported
image imported back gives the same chunks; the radio restarts on it; the three refusals leave the card alone; no network,
no page errors): PASS on TH-D74 V1.11, TH-D75 V1.03 stock and FrankenVerter. `web/tests/chromium_card_synth.py d74|d75`
(no updater, no Kenwood bytes: a synthetic sparse 4 GiB card back byte for byte at five marks, one in the last sector; a
1 GiB image exported as 4 GiB with zeros after; erase): PASS on both pages.
Measured and dropped this iteration: wasm with `-mbulk-memory -mnontrapping-fptoint -msign-ext` (Node, D75 8 s with the DSP,
same speaker output: 26.7/23.5 s vs 26.4/24.2 s for the current build, within noise). A fresh native profile of the
live benchmark (squelch open, speaker identical): c674x_run 38.8 % (of it: commit() ~24 %, exec_one dispatch ~8 %, packet
cache tag compare ~8 %), arm_run 15.6 %, step() 12.4 %, exec_mem 9.3 %, ARM fetch 6.0 %: flat, as in iteration 9. The
packet translator remains the one lever for sound and was not started (it does not fit one iteration with a byte-identical
speaker as the gate).
Also dropped: the pending-write queue with 32-bit due cycles (12-byte entries instead of 16): live benchmark 79.25 -> 82.57 G
open, 68.21 -> 70.83 G closed (speaker identical; the wrap-safe compares cost more than the smaller copies save).
The same three operations as HTTP routes, in panel.py (desktop, Linux and Windows) and in backend.js (web), so that one
panel.js serves both: `GET /api/card` (the raw image; desktop: streamed from RUN/card.img with Content-Disposition
`th-d74-microsd.img`, 404 + error text without a card), `POST /api/card/import` (raw image as the body, header `X-Card-Image`
required as `X-Updater-Name` is for /api/import; desktop: streamed to disk, zeros skipped (sparse), padded to 4 GiB because
QEMU wants a power-of-2 card, the same three refusals, a running radio is stopped and started again on the new card),
`POST /api/card/erase` (JSON body; a blank card from tools/sd_image.py, same restart). For a download button: on the web
page call `thd7xBackend.cardDownload()` (a link to /api/card cannot reach the page's fetch layer); on the desktop a plain
link to /api/card. Tests: `python3 -m pytest -q tests/test_panel_card.py` (panel.py without QEMU, synthetic 1 GiB card:
import sparse, export 4 GiB with the marks, erase, refusals, header required) 5/5 PASS; with QEMU (-M thd74, a ready
V1.11 image, outside the repo): start, export (4 GiB) while running, erase (radio restarts, ready after 10 s), import
the export (radio restarts, ready after 6 s), export again equal: PASS. chromium_card_synth.py also drives the three routes.
The Windows installer is NOT rebuilt (still 0.2.0 at eded6a1, without these routes; nothing in panel.js uses them yet).
Final pages of iteration 10 (from 6c0f406; the worker unchanged): th-d74 sha256 d027f82020bd5f80..., th-d75 53780766f63eaf75...;
chromium_page.py d74 stock and d75 FrankenVerter PASS (card kept, database version 1), chromium_rollback.py PASS
against the iteration 9 D74 page, chromium_card.py PASS (d74, d75 stock), chromium_card_synth.py PASS (both), chromium_sound.py
d75 PASS (radio 1.008x, sound 0.56x); one build earlier: chromium_page.py d75 stock and chromium_card.py d75 FrankenVerter PASS,
chromium_sound.py d74 PASS (radio 0.994x, sound 0.51x measured over the run, 0.39x on the status line at its end; host load ~13-15).

### Iteration 11: the packet cache was thrashing; Windows installer 0.2.1

Looking at cycles and L2 misses instead of instructions alone (`perf stat -e instructions:u,cycles:u,l2_rqsts.miss:u`)
showed what the instruction counts had hidden: 79 % of the L2 misses of the live benchmark were in `run_plain()`, at
the packet-cache tag load, and the cache refilled 6.2 M packets per 10 s (of 137 M issued). Two causes, both fixed:
- The slot hash `(pc >> 2) ^ ((pc >> 1) & 1) << 12 ^ (pc >> 15)` cancels pc bit 1 against bit 14: `pc` and
  `pc ^ 0x4002` always land in the same slot, whatever the table size, and the radio's DSP code has many such pairs
  (5.8 M of the refills were those evictions). Now: the halfword index `pc >> 1` over 2^17 slots (all 256 KB of L2
  RAM, where the code runs, without collisions; the top nibble moves shared RAM and DDR elsewhere): 0.13 M refills.
- The table held 16384 fixed slots of 588 bytes (9.6 MB, one 4 KB page per lookup). Now the packet records sit one
  after another in a 4 MB arena in the order they first ran (code that runs together lies together), and the table
  holds only `pc` and the record's offset (8 bytes a slot, 1 MB); a full arena starts over (3 times per 10 s).
Live benchmark (TH-D75, 10 s, squelch open; speaker byte-identical; interleaved runs on the shared host):
| | host instructions | cycles | L2 misses |
|---|---|---|---|
| iteration 10 (fced028) | 79.25 G | 43.6-52.1 G (6 runs, median ~47) | 0.36 G |
| arena only (72f0381) | 80.48 G | 42.3-51.9 G (9 runs, median ~43) | 0.25 G |
| arena + hash (40fea93) | 78.50 G | 40.35-40.72 G (3 runs) | 0.21 G |
Squelch closed: 68.21 -> 67.29 G instructions, 34.6 G cycles, speaker identical. C674x suite (cl6x -O0/-O3) PASS.
Wasm (Node, `node_dsp2.mjs ENGINE.wasm ready75.bin 12 2 tone.raw@8`, the DSP in its own instance as in the page; speaker
identical): DSP side 20.45-22.03 s (fced028) -> 18.03-18.90 s (40fea93), interleaved, 3 runs each: about 12-15 % faster.
Windows installer 0.2.1 (`TH-D74-Emulator-Setup-0.2.1.exe`): panel.py with the microSD card routes of iteration 10 and
QEMU rebuilt from this tree (the DSP with the cache fix). Tested under wine (installed silently, then the installed
embeddable Python runs the launcher): import, first boot, main screen, MENU, PTT, and the card routes (GET /api/card is
4 GiB with an MBR, erase and import restart the radio, the refusal, export after import padded to 4 GiB with the
same bytes) on TH-D75 V1.03 and TH-D74 V1.11.
Pages rebuilt at 40fea93 (worker sha256 37f31b248b0e0395...; th-d74 sha256 00270898105670f5..., th-d75 ecd2ec4e16be90a4...):
chromium_sound.py d75 PASS (radio 0.996x, sound 0.60x over the run, 0.63x on the status line; rx tone RMS 5053) and d74 PASS
(radio 0.997x, sound 0.56x / 0.49x; RMS 5819) at host load 10-13; iteration 10 on this host: d75 0.56x, d74 0.51x. The gain
shows in the controlled measurements above; in Chromium it is within the host's noise. chromium_page.py d74 (stock V1.11)
and d75 (FrankenVerter V1.03, kind 'frank') PASS (card kept, IndexedDB version 1, no network, no page errors).

### Iteration 12: pending-write wheel, packet chaining, SPLOOP epilog in run_kernel; where the DSP time goes

Three changes, each held to the gate (speaker byte-identical on both live benchmarks, C674x suite cl6x -O0/-O3 12/12 PASS,
Node wasm speaker identical to 40fea93):
- Pending register writes sit in a timing wheel by the cycle they become visible (32 slots of 64): `commit()` drains
  the slot of the cycle instead of scanning and compacting one list every cycle. Where one commit covers several
  cycles with writes in more than one slot, they are applied in issue order (a sequence number), as the list did.
- `run_plain()` chains packet records: each record keeps the record that ran after it last time (checked against the
  arena's generation), so most packets skip the hash-table lookup.
- `run_kernel()` also runs the SPLOOP cycles where only part of the stage issues (epilog), filtered as `step()` does.
Measured (TH-D75 live benchmark, 10 s, squelch open; interleaved runs, host load 9-13):
| | host instructions | cycles |
|---|---|---|
| 40fea93 | 78.50 G | 41.3-50.6 G (7 runs; 42.7-43.9 in the quieter ones) |
| wheel + chaining (4d00b2f) | 80.60 G | 39.8-42.1 G (3 runs) |
| + epilog (da4628b) | 80.22 G | 40.0-43.0 G (2 runs) |
Squelch closed: 67.3 -> 69.5 G instructions, cycles 39.8-47.7 G -> 40.8-50.5 G. Wasm (Node, `node_dsp2.mjs ... 12 2
tone.raw@8`, DSP side): 40fea93 20.87 / 18.03 / 17.59 s, this one 26.30 (first run) / 18.39 / 16.55 s. Chromium
(chromium_sound.py d75, load 6-7, interleaved): this page 0.69x, 0.68x; the 40fea93 page 0.63x, 0.68x. In short: at
most a few per cent, inside the host's noise. Not a user-visible gain; the pages are not offered for publishing.

Where the time goes (DSP counters, 10 s live, squelch open): 137.4 M execute packets, 313 M instructions, 2.78 G
cycles of which 2.56 G idle (skipped at once) and 91 M NOP cycles. Packets by path: 105.6 M from `run_plain()`'s
records, 11.8 M from `run_kernel()`, 22.4 M through `step()` (21.2 M of them inside an SPLOOP, nearly all in its
loading phase: the epilog change moved only 0.4 G host instructions). The DSP side costs ~54 G host instructions:
~390 per packet, ~170 per DSP instruction, and the profile is flat (no source line above 4 %: the `xk` dispatch, the
condition test, the pending write, the commit loop, the record walk). There is no single hot spot left to fix; what
costs is the interpretation itself: reading the 80-byte `C6xInsn` fields, two levels of dispatch, the pending-write
queue for every result. The next step is the packet translator: per record, pre-resolved operations (handler
pointer, operand pointers, the condition folded into the handler), results with no delay slots written straight to
a shadow register file at the end of the packet, and SPLOOP loading recorded once per loop address and replayed.
Tried and dropped: writing results without delay slots straight to the register file in packets where no other
instruction reads them (checked per record at creation, and only when no earlier write is due in the next cycle):
speaker identical, but 80.2 -> 82.8 G host instructions, since every pending write pays the extra test. It belongs
in the translator, decided per operation at translation time, not as a run-time flag.
Final pages of this iteration (da4628b, not offered for publishing): chromium_sound.py d74 PASS (0.49x, load 5.9) and d75
PASS (0.51x, load 11.6): the same range as 40fea93 on this host.

### Iteration 13: delay-0 results straight to the register file, decided per packet record

A first piece of the packet translator. When `run_plain()` makes a packet record, `epc_direct()` marks the instructions
whose result has no delay slots (fast table forms with delay 0, MVK/MVKH, the base update of `*R++`-style loads and
stores) and goes to a register that no other instruction of the packet reads or writes. They get their own dispatch
kinds (`XK_FASTD`, `XK_MVKD`, `XK_MVKHD`, `XK_MEMD`) that write `c->r[]` at issue instead of queueing a pending write.
That is the same thing, because a delay-0 write becomes visible at the start of the next cycle, and nothing runs
between the issue and that commit in `run_plain()` (a deferred DP stage or an interrupt makes it return first).
Reads are known exactly for the fast forms, MVK/MVKH, NOP, loads and stores. For anything `exec_insn()` runs, every
register field counts as read, with the other half of a pair, plus CALLP's B3/A3. Two writes to one register in one
cycle are not allowed by the ISA and are left alone anyway. The marks live only in the record copies; `step()` and
the loop buffer keep the plain kinds. `-DNO_EPC_DIRECT` turns it off.
Per 10 s live: 47 M fast, 13.5 M MVK, 3.6 M MVKH and 12.5 M base updates now skip the queue; 222 M pending writes remain.
Measured (TH-D75 live benchmark, 10 s, perf host instructions; host load 14-19, so the cycle counts mean little):
| | squelch open | squelch closed | speaker |
|---|---|---|---|
| 40bfd50 (iteration 12) | 80.22 G | 69.48 G | |
| fast/MVK/MVKH, known packets only | 78.08 G | 67.81 G | identical |
| + load/store base updates (1c0ed12) | 77.88 G | 67.28 G | identical |
| + every exec_insn() packet, conservative reads (2224838) | 77.80 G | 67.21 G | identical |
So it is about 3 % fewer host instructions. C674x suite 12/12 PASS. Node wasm (`node_dsp2.mjs ... 12 2 tone.raw@8`):
speaker md5 eea15a46... (identical); DSP side 27.7 / 29.2 s against 28.4 / 28.6 s for iteration 12, inside the noise of
a host at load 19. The wasm grows by 37 KB (the direct variants of exec_fast/exec_mem are inlined).
Tried and dropped: the same marks per SPLOOP kernel stage in `run_kernel()` (copies of the stage's instructions).
It made things worse: 78.53 / 67.51 G, because the lists are rebuilt for every loop invocation and the loops run only
a few iterations, so the O(n²) check costs more than it saves.
Not a user-visible gain on its own; the pages are not offered for publishing.

### Iteration 14: SPLOOP loading replay; one RAM lookup per double-word access

The first iteration of a software-pipelined loop (loading) ran through `step()` every time: the body comes from
memory while the earlier stages issue from the loop buffer. A loop loads the same way at every invocation, so `step()`
now records each loading cycle once (`lrec_cycle()`): copies of the memory packet's instructions, the issue order of
the whole cycle (memory packet and buffer entries, loads before stores as `step()`'s two passes), the buffer entries the
cycle adds, the buffer counts after it, and the SPKERNEL(R) at the end. `run_loading()` replays it while every condition
`step()` tests holds: no branch in flight, not idle, no zero-trip or reload, nothing draining, the same `nop_left`
state and the same pc. The iteration limit (`k - lc < started * ii`, short trip counts end iterations inside loading)
is still tested per buffer entry at replay, so loops with a small ILC replay too. When the buffer already holds that
loop's entries from its last invocation, the copies are skipped. Records are keyed by the body's first pc (1024
slots) and by ii/kind/condition, and are valid while the decode generation is unchanged. `-DNO_RUN_LOADING` turns
it off; `-DLRSTAT` prints counters.
Per 10 s live: 11.7 M loading cycles replayed, 0.36 M left to `step()` (was 12 M); `step()` falls from 15.6 % to
7.7 % of the profile, but `run_loading()` takes 7.1 %: the instructions themselves cost what they did.
The second change: LDDW/LDNDW/STDW/STNDW look up RAM once for both words when they lie in one range (else the two
word accesses as before).
Measured (TH-D75 live benchmark, 10 s, perf host instructions; host load 10-20):
| | squelch open | squelch closed | speaker |
|---|---|---|---|
| 74a4723 (iteration 13) | 77.81 G | 67.22 G | |
| loading replay, first version (64 slots, records reallocated) | 78.78 G | 68.11 G | identical |
| 1024 slots, loops with short trip counts, packed records (521848e) | 76.99 G | 66.69 G | identical |
| + one lookup per double word (5bfdeab) | 76.72 G | 66.54 G | identical |
About 1.4 % fewer host instructions. C674x suite 12/12 PASS. TH-D74 8 s native run: speaker and LCD identical to
iteration 13. Node wasm (`node_dsp2.mjs ... 12 2 tone.raw@8`): speaker md5 eea15a46... (identical); DSP side
25.1 / 16.1 s against 18.1 / 16.3 s for iteration 13, which is the host's noise.
Tried and dropped (each measured, then reverted):
- MPYSP/ADDSP with two registers and direct ADD/OR as their own dispatch kinds in `exec_one()`: 77.52 / 67.19 G, worse
  (the larger switch, inlined in five places, costs more than the second dispatch it saves).
- Branch-free conditions (`r[64]` = 0 as the slot of unconditional instructions): 77.25 G, cycles the same within noise.
- An inline fast `sp_end_cycle()` for kernel and loading cycles: 78.21 / 67.87 G, worse (code layout of `run_kernel`).
Where the rest of `step()` goes now (10 s live): 4.4 M cycles after the kernel while memory fetch is back on (epilog
with the post-loop code), 2.5 M reloaded (nested-loop) cycles, 1.1 M plain packets `run_plain()` declines, 0.36 M loading.
Not a user-visible gain on its own; the pages are not offered for publishing.

### Iteration 15: threaded dispatch (native only); cheaper DSP worker messages (wasm)

Each decoded C674x instruction now carries its handler (`C6xInsn.fn`), chosen at decode by `set_fn()` (and again by
`epc_direct()`) from the dispatch kind, the mnemonic, the operand kinds (both registers or not), the condition (none or
a register) and whether the result goes straight to the register file: `exec_one()` is one indirect call, with no `xk`
switch, no mnemonic switch, and the delay a constant. Handlers exist for the 45 fast ALU forms (8 variants each, from
one macro list), loads and stores per mnemonic (`exec_mem_k()` inlined with the mnemonic constant), NOP/MVK/MVKH and
the hand-decoded forms (B, BNOP, BDEC, BPOS, CALLP, ADDKPC, ADDK, ADDA*L, EXTK/EXTUK/SETK/CLRK, SPLOOP markers);
everything else goes through the old switch (`exec_xk()`). `-DNO_FN` is the iteration 14 code and layout;
`-DFN_SWITCH` dispatches the same handlers, always inlined, through one switch on an index (`C6xInsn.fop`).
Native (TH-D75 live benchmark, 10 s, gcc -O2, perf host instructions):
| | squelch open | squelch closed | speaker |
|---|---|---|---|
| 6f8c99e (iteration 14) | 76.71 G | 66.54 G | |
| ALU handlers (7dfbb92) | 74.84 G | 65.37 G | identical |
| + loads/stores per mnemonic (3174a79) | 73.66 G | 64.38 G | identical |
| + hand-decoded forms (7dfcbbb) | 72.58 G | 63.46 G | identical |
| FN_SWITCH (same handlers, one switch) | 76.89 G | | identical |
About 5.4 % (open) / 4.6 % (closed) fewer host instructions, cycles -3..-6 %. C674x suite 12/12 PASS after each step;
TH-D74 8 s native: speaker and LCD identical to the iteration 14 build. The QEMU build (desktop and Windows) uses the
handlers; it compiles (only the two old warnings) and TH-D75 V1.03 boots with the DSP keeping up (load 5.5 %,
behind ~0 ms; 25 s, `THD74_DEBUG=dsp`). Windows cross build NOT rerun.

In wasm (zig cc / clang, V8 in Node 22) none of it pays: Node lock-step TH-D75 12 s (`node_dsp2.mjs ... 12 2
tone.raw@8`), whole process host instructions: iteration 14 119.95 G; handler pointers 123.35 G (and a 2.4 MB wasm
instead of 1.9 MB); FN_SWITCH 121.86 G (5.1 MB wasm); loads/stores per mnemonic inside the old switch 121.57 G. A 1 s
run shows about 0.5-0.8 G of each of these is the fixed cost of compiling the larger module; the rest is still a loss.
So `web/engine/build.py` and `web/build_wasm.sh` build with `-DNO_FN`: 120.3 G (layout as iteration 14).

Where the wasm time goes (V8 `--perf-basic-prof`, same run): `c674x_run` 39 %, `exec_mem` 9 %, ARM (`arm_run`,
`exec_thumb`, `fetch`, `ldm_stm`, `rd`, `wr`) 27 %, `run_loading` 4.6 %, and the DSP worker messages 7.2 %
(`thd74_dsp_remote_out` 3.7 % + `e_dspw_out` 3.5 %): both sides diff 896 KB of windows against their shadow copies for
every one of the 2369 messages. They now skip equal 128-byte blocks first (f5ff13a): 120.3 -> 114.5 G (-4.8 %),
speaker md5 identical; the two functions fall to 2.3 %. 512-byte blocks: 116.2 G (worse, dropped).
Not offered for publishing on its own (about 5 % in wasm; the pages are not rebuilt).

### Iteration 16: what iterations 12-15 add up to in the browser; pages rebuilt
Node wasm lock-step TH-D75 12 s (`node_dsp2.mjs ... 12 2 tone.raw@8`, whole process, 2 interleaved rounds, speaker md5
eea15a46... in all): the published-candidate engine 40fea93 130.17 / 130.17 G host instructions, DSP side 18.0 / 18.2 s;
HEAD 114.48 / 114.49 G, DSP side 15.7 / 15.9 s: -12.1 % instructions, -13 % DSP time.
Chromium, `chromium_sound.py d75` with the stock V1.03 updater, host load 5-7, interleaved: HEAD page 0.73x, 0.73x
real time for sound (status line 0.76x, 0.75x); 40fea93 page 0.68x, 0.65x (0.58x, 0.63x). About +10 % measured sound
speed, so the pages are rebuilt from f777378 and offered again. Tested on them: `chromium_sound.py d74` PASS (radio
1.010x, sound 0.80x, status line 0.83x, load ~5-6), `chromium_page.py` d74 stock, d75 stock, d75 FrankenVerter PASS
(themes, knob, reload, card, no network, no errors), `chromium_card_synth.py d75` PASS, `chromium_rollback.py` (new page, it11 page, new page)
PASS, `importer_fixtures.mjs` PASS, `release_check.sh` 0 findings.
Tried and dropped (Node, same run): `-mbulk-memory` 117.2 G and `-mbulk-memory -msimd128` 117.2 G against 114.5 G
(memory.copy for the many small copies loses in V8); `-O3` gives a byte-identical wasm to `-O2` under zig cc 0.13.
`build.py` takes `THD7X_WASM_OPT` and passes `THD7X_WASM_CFLAGS` to the link too, for such experiments.
