// SPDX-License-Identifier: GPL-2.0-or-later
// TH-D7x engine worker (contract: see web/engine/README.md). Built into one file with the wasm inlined.
'use strict';
const WASM_B64 = '/*WASM*/';
// key codes of the IC730 keypad controller (qemu-machine/src/thd74_ic730.c, as emu/panel/panel.py)
const KEYS = { MODE: 0x33, MENU: 0x32, AB: 0x31, F: 0x30, MONI: 0x04, UP: 0x43, DOWN: 0x42, LEFT: 0x41, RIGHT: 0x40,
  ENT: 0x14, '1': 0x03, '2': 0x13, '3': 0x23, '4': 0x02, '5': 0x12, '6': 0x22, '7': 0x01, '8': 0x11, '9': 0x21,
  '0': 0x10, STAR: 0x00, HASH: 0x20, MHZ: 0x00, MARK: 0x10 };
const GPIO_IDLE = 0x8800A080, GPIO_PTT = 0x00000080, GPIO_POWER = 0x80000000;
let E = null, mem8 = null, gpio = GPIO_IDLE, paused = false, maxSpeed = false, timer = 0, last = 0, debt = 0;
let lastFrameHash = -1, speed = 0, frames = 0, statAt = 0, radio = 'thd74';
let later = [];                 // timed actions in virtual time: {at: µs, fn}
const after = (us, fn) => { later.push({ at: E.e_virtual_us() + us, fn }); later.sort((a, b) => a.at - b.at); };
let firstBoot = null;           // TH-D74 image without a settings store: {sum, since} until the store is written
let dsp = false, dspShare = 1000, audN = 0, audAt = 0, audRate = 0;   // DSP on: its share of guest time (per mille), sound rate
let knobTaps = 0;               // TH-D75: queued knob detents, played as UP/DOWN taps (+ = clockwise)

function wasiImports(module) {
  // a minimal WASI: no files, no args, clock from performance.now(); everything else fails cleanly
  const view = () => new DataView(E.memory.buffer);
  const impl = {
    fd_write(fd, iovs, n, nwritten) {
      const v = view(); let total = 0, s = '';
      for (let i = 0; i < n; i++) {
        const p = v.getUint32(iovs + 8 * i, true), l = v.getUint32(iovs + 8 * i + 4, true);
        s += new TextDecoder().decode(new Uint8Array(E.memory.buffer, p, l)); total += l;
      }
      if (s.trim()) console.log('[engine]', s.trimEnd());
      v.setUint32(nwritten, total, true); return 0;
    },
    clock_time_get(id, prec, out) { view().setBigUint64(out, BigInt(Math.round(performance.now() * 1e6)), true); return 0; },
    clock_res_get(id, out) { view().setBigUint64(out, 1000n, true); return 0; },
    random_get(buf, len) { crypto.getRandomValues(new Uint8Array(E.memory.buffer, buf, len)); return 0; },
    environ_sizes_get(c, s) { const v = view(); v.setUint32(c, 0, true); v.setUint32(s, 0, true); return 0; },
    environ_get() { return 0; },
    args_sizes_get(c, s) { const v = view(); v.setUint32(c, 0, true); v.setUint32(s, 0, true); return 0; },
    args_get() { return 0; },
    fd_prestat_get() { return 8; },          // EBADF: no preopened directories
    proc_exit(code) { throw new Error('engine exited with ' + code); },
  };
  const imp = {};
  for (const i of WebAssembly.Module.imports(module)) {
    (imp[i.module] ??= {})[i.name] = impl[i.name] || (() => 52);   // ENOSYS
  }
  return imp;
}

function qom(path, prop, value) {
  const s = new TextEncoder().encode(`${path}\0${prop}\0${value}\0`);
  new Uint8Array(E.memory.buffer, E.e_str(), s.length).set(s);
  if (E.e_qom_set() !== 0) {
    const p = E.e_str(), m = new Uint8Array(E.memory.buffer, p, 256);
    postMessage({ t: 'error', text: 'qom-set: ' + new TextDecoder().decode(m.subarray(0, m.indexOf(0))) });
  }
}
const setGpio = () => qom('/machine/gpio', 'in0', '0x' + (gpio >>> 0).toString(16));

function sendFrame(force) {
  const p = E.e_lcd(), w = E.e_lcd_w(), h = E.e_lcd_h();
  if (!p || !w) return;
  const px = new Uint32Array(E.memory.buffer, p, w * h);
  let hash = 0;
  for (let i = 0; i < px.length; i += 7) hash = (hash * 31 + px[i]) | 0;
  if (!force && hash === lastFrameHash) return;
  lastFrameHash = hash;
  const rgb = new Uint8Array(w * h * 3);
  for (let i = 0, j = 0; i < px.length; i++, j += 3) { const v = px[i]; rgb[j] = v >> 16; rgb[j + 1] = v >> 8; rgb[j + 2] = v; }
  frames++;
  postMessage({ t: 'frame', w, h, rgb }, [rgb.buffer]);
}

// pacing: keep virtual time with wall time (or run flat out with speed.max); 16 ms ticks
function tick() {
  if (paused || !E) return;
  const now = performance.now();
  debt = Math.min(debt + (now - last), 200); last = now;
  const t0 = now; let ran = 0;
  while ((maxSpeed || firstBoot || debt >= 5) && performance.now() - t0 < 12) {
    while (later.length && E.e_virtual_us() >= later[0].at) later.shift().fn();
    E.e_run(5000); ran += 5; debt -= 5;
    if (firstBoot && E.e_virtual_us() >= firstBoot.next) { firstBoot.next += 1e6; firstBootStep(); if (!firstBoot) break; }
  }
  if (debt < -50) debt = -50;
  const d = performance.now() - t0;
  if (ran && d > 0.2) speed = speed ? speed * 0.9 + (ran / d) * 0.1 : ran / d;
  sendFrame(false);
  const na = E.e_audio_take();
  if (na) {
    const pcm = new Int16Array(E.memory.buffer, E.e_audio(), na).slice();
    postMessage({ t: 'audio', rate: 48000, pcm }, [pcm.buffer]);
  }
  audN += na;
  if (now - statAt > 500) {
    statAt = now;
    if (dsp) {
      // samples per wall second (48000 = sound at real time); the DSP's share follows the headroom so that the
      // radio itself keeps real time: below 1.0x the sound has gaps, the UI does not slow down
      if (audAt) audRate = audRate ? audRate * 0.5 + 0.5 * audN * 1000 / (now - audAt) : audN * 1000 / (now - audAt);
      audN = 0; audAt = now;
      if (!firstBoot && !maxSpeed && speed) {
        dspShare = Math.max(50, Math.min(1000, dspShare * Math.max(0.7, Math.min(1.15, speed / 1.15))));
        E.e_set_dsp_share(Math.round(dspShare));
      }
    }
    postMessage({ t: 'stat', speed, vtime: E.e_virtual_us() / 1e6, idle: E.e_idle_us() / 1e6, insns: E.e_insns(),
                  frames, radio, firstBoot: !!firstBoot, dsp, dspShare: dsp ? Math.round(dspShare) : 0, audioRate: dsp ? Math.round(audRate) : 0, tx: !(gpio & GPIO_PTT), off: false, dirty: !!E.e_flash_dirty() });
  }
}

// the settings store (NOR sectors 5-10, as tools/thd74_import.py store_state): model type byte of chunk 0, or null
function storeType(f) {
  let hits = [];
  for (let sec = 0xA0000; sec < 0x160000; sec += 0x20000) {
    if (!(f[sec] & 0x80) || f[sec + 1] !== 0x3F || (f[sec] & 0x7F)) continue;
    for (let k = 0; k < (0x400 - 8) / 2; k++)
      if (f[sec + 8 + 2 * k] === 0x3F && f[sec + 9 + 2 * k] === 0) hits.push(f[sec + 0x400 + k * 0x100]);
  }
  return hits.length === 1 ? hits[0] : null;
}
function storeSum(f) { let h = 0; for (let i = 0xA0000; i < 0x160000; i += 4) h = (h * 31 + f[i] + (f[i + 1] << 8) + f[i + 2] * 65536 + f[i + 3] * 16777216) | 0; return h; }
// First boot (TH-D74): the firmware writes its settings store, then waits on its logo for a power cycle. Run flat
// out until the store has a model type and has not changed for 5 s (at least 20 s), then reset and power on.
function firstBootStep() {
  const f = new Uint8Array(E.memory.buffer, E.e_flash(), E.e_flash_size()), t = E.e_virtual_us() / 1e6, h = storeSum(f);
  if (h !== firstBoot.sum) { firstBoot.sum = h; firstBoot.since = t; }
  if (storeType(f) !== null && t - firstBoot.since >= 5 && t >= 20) {
    firstBoot = null;
    E.e_reset();
    after(500000, () => pressPowerFor(2000));
    postMessage({ t: 'firstboot', done: true, secs: t });
  }
}

function knobTap() {
  if (!knobTaps) return;
  const k = knobTaps > 0 ? KEYS.UP : KEYS.DOWN;
  knobTaps -= Math.sign(knobTaps);
  qom('/machine/ic730', 'down', '0x' + k.toString(16));
  after(100000, () => { qom('/machine/ic730', 'up', '0x' + k.toString(16)); after(100000, knobTap); });
}

function pressPowerFor(ms) {   // as the desktop panel: hold the power key
  gpio &= ~GPIO_POWER; setGpio();
  after(ms * 1000, () => { gpio |= GPIO_POWER; setGpio(); });
}

onmessage = async ({ data: d }) => {
  try {
    switch (d.t) {
    case 'load': {
      if (E) throw new Error('already loaded: start a new worker for another image');
      const bin = Uint8Array.from(atob(WASM_B64), c => c.charCodeAt(0));
      const module = await WebAssembly.compile(bin);
      E = (await WebAssembly.instantiate(module, wasiImports(module))).exports;
      E._initialize?.();
      // settings (if any) is the flash as the firmware last wrote it; else the image
      const src = new Uint8Array(d.settings || d.image);
      const p = E.e_alloc(src.length);
      new Uint8Array(E.memory.buffer, p, src.length).set(src);
      E.e_set_rtc(Date.now() / 1000 - new Date().getTimezoneOffset() * 60);
      // the radio: as asked, else from the firmware header at flash 0x200080 (EX-5210 = TH-D75)
      const hdr = String.fromCharCode(...src.subarray(0x200080, 0x200087));
      radio = d.machine === 'thd75' || d.machine === 'thd74' ? d.machine : hdr === 'EX-5210' ? 'thd75' : 'thd74';
      dsp = !!d.dsp;
      const rc = E.e_load(p, src.length, radio === 'thd75' ? 1 : 0, d.dsp ? 1 : 0);   // DSP (sound) only when asked: it costs speed
      if (rc) throw new Error('the image does not start (code ' + rc + ')');
      if (radio === 'thd74' && storeType(src) === null) {
        firstBoot = { sum: 0, since: 0, next: 1e6 };
        postMessage({ t: 'firstboot', done: false });
      }
      E.e_run(500000);                // 0.5 s, then hold the power key 2 s
      pressPowerFor(2000);
      last = performance.now(); debt = 0;
      timer = setInterval(tick, 16);
      postMessage({ t: 'ready', radio });
      break;
    }
    case 'key': {
      const code = KEYS[d.k];
      if (code === undefined) throw new Error('unknown key ' + d.k);
      qom('/machine/ic730', d.down ? 'down' : 'up', '0x' + code.toString(16));
      break;
    }
    case 'encoder':
      if (radio === 'thd75') {
        // the D75's encoder input is not modelled right yet (the frequency jumps): a detent is a tap of UP / DOWN,
        // which tunes one step as the knob does (as the desktop D75 panel)
        const idle = !knobTaps;
        knobTaps = Math.max(-16, Math.min(16, knobTaps + (d.steps | 0)));
        if (idle) knobTap();
      } else qom('/machine/gpio', 'encoder', String(d.steps | 0));
      break;
    case 'ptt': gpio = d.down ? gpio & ~GPIO_PTT : gpio | GPIO_PTT; setGpio(); break;
    case 'power': gpio = d.down ? gpio & ~GPIO_POWER : gpio | GPIO_POWER; setGpio(); break;
    case 'pause': paused = true; break;
    case 'resume': paused = false; last = performance.now(); debt = 0; break;
    case 'speed': maxSpeed = !!d.max; break;
    case 'save': {
      const f = new Uint8Array(E.memory.buffer, E.e_flash(), E.e_flash_size()).slice();
      postMessage({ t: 'saved', settings: f.buffer }, [f.buffer]);
      break;
    }
    // the volume knob is the ADC's channel 3 (0..255, as emu/panel/panel.py); v is that value
    case 'volume': qom('/machine/adc', 'ch3', String(Math.max(0, Math.min(255, Math.round(+d.v || 0))))); break;
    case 'rx': case 'mic': break;   // audio in: not in this build yet
    default: throw new Error('unknown message ' + d.t);
    }
  } catch (e) {
    postMessage({ t: 'error', text: String(e && e.message || e) });
  }
};
