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
// the DSP in a second worker (this same script, started by itself): the two exchange the DSP's memory windows and
// CHIPSIG as messages (thd74_dsp.c, remote DSP), one in flight; the DSP worker posts its sound to the page itself
let dspWorker = null, dspBuf = 0, dspBufLen = 0, dspMsgs = 0, dspRole = false, D = null;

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

// pacing: keep virtual time with wall time (or run flat out with speed.max); 16 ms ticks. With the DSP on, the
// engine is short of CPU: a tick that ends behind schedules the next one at once (a MessageChannel message, which
// no timer clamping delays) instead of idling until the next 16 ms tick, so the worker can use its whole thread
// (the 16 ms interval alone allows 12 of every 16 ms). Messages from the page still run between ticks.
const kick = new MessageChannel();
let kicked = false;
let rxUntil = 0;                // 'rx' audio: virtual time (us) at which band A's squelch closes again
kick.port1.onmessage = () => { kicked = false; tick(); };
function tick() {
  if (paused || !E) return;
  const now = performance.now();
  debt = Math.min(debt + (now - last), 200); last = now;
  const t0 = now; let ran = 0;
  while ((maxSpeed || firstBoot || debt >= 5) && performance.now() - t0 < 12) {
    while (later.length && E.e_virtual_us() >= later[0].at) later.shift().fn();
    E.e_run(5000); ran += 5; debt -= 5;
    if (dspWorker) dspPump();
    if (firstBoot && E.e_virtual_us() >= firstBoot.next) { firstBoot.next += 1e6; firstBootStep(); if (!firstBoot) break; }
  }
  if (rxUntil && E.e_virtual_us() >= rxUntil) { rxUntil = 0; qom('/machine/adc', 'ch6', '0x80'); }
  if (debt < -50) debt = -50;
  if (dsp && !firstBoot && debt >= 5 && !kicked) { kicked = true; kick.port2.postMessage(0); }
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
      if (!dspWorker && !firstBoot && !maxSpeed && speed) {
        dspShare = Math.max(50, Math.min(1000, dspShare * Math.max(0.7, Math.min(1.15, speed / 1.05))));
        E.e_set_dsp_share(Math.round(dspShare));
      }
    }
    postMessage({ t: 'stat', speed, vtime: E.e_virtual_us() / 1e6, idle: E.e_idle_us() / 1e6, insns: E.e_insns(),
                  frames, radio, firstBoot: !!firstBoot, dsp, dspShare: dspWorker ? 1000 : dsp ? Math.round(dspShare) : 0, dspWorker: !!dspWorker, dspGivenMs: dspWorker ? Math.round(E.e_dsp_given_ms()) : 0, audioRate: dsp ? Math.round(audRate) : 0, tx: !(gpio & GPIO_PTT), off: false, dirty: !!E.e_flash_dirty() | !!E.e_card_dirty() });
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

function pressPowerFor(ms) {   // as the desktop panel: hold the power key
  gpio &= ~GPIO_POWER; setGpio();
  after(ms * 1000, () => { gpio |= GPIO_POWER; setGpio(); });
}

function dspPump() {
  const p = E.e_dsp_out();
  if (!p) return;
  const n = E.e_dsp_out_len(), buf = new Uint8Array(E.memory.buffer, p, n).slice();
  E.e_dsp_sent();
  dspMsgs++;
  dspWorker.postMessage({ t: 'dsp-msg', buf }, [buf.buffer]);
}
function dspReply({ data: m }) {
  if (m.t === 'dsp-reply') {
    if (m.buf.length > dspBufLen) { dspBufLen = m.buf.length + 65536; dspBuf = E.e_alloc(dspBufLen); }
    new Uint8Array(E.memory.buffer, dspBuf, m.buf.length).set(m.buf);
    E.e_dsp_in(dspBuf, m.buf.length);     // the next message goes after the next run slice (tick): no ping-pong
  } else if (m.t === 'audio') {
    audN += m.pcm.length;
    postMessage(m, [m.pcm.buffer]);
  } else postMessage(m);
}
function startDspWorker() {
  try {
    // build.py wraps this script in thd7xWorker(): its own text makes the second worker's blob
    const src = typeof thd7xWorker === 'function' ? '(' + thd7xWorker.toString() + ')();\n' : null;
    const w = new Worker(src ? URL.createObjectURL(new Blob([src], { type: 'text/javascript' })) : self.location.href);
    w.onmessage = dspReply;
    w.onerror = e => { postMessage({ t: 'error', text: 'DSP worker: ' + (e.message || 'failed') }); };
    w.postMessage({ t: 'dsp-role' });
    return w;
  } catch (e) {
    return null;            // no nested workers here: the DSP shares this worker's thread
  }
}
async function instantiate() {
  const bin = Uint8Array.from(atob(WASM_B64), c => c.charCodeAt(0));
  const module = await WebAssembly.compile(bin);
  const X = (await WebAssembly.instantiate(module, wasiImports(module))).exports;
  return X;
}
// the DSP worker's side: run the DSP to the ARM's time, reply with its changes, post the sound to the page
let dspQueue = Promise.resolve();
function dspRoleMessage(d) {
  if (d.t === 'dsp-msg') {
    const n = d.buf.length;
    if (n > dspBufLen) { dspBufLen = n + 65536; dspBuf = D.e_alloc(dspBufLen); }
    new Uint8Array(D.memory.buffer, dspBuf, n).set(d.buf);
    if (D.e_dspw_in(dspBuf, n)) throw new Error('DSP worker: bad message');
    D.e_dspw_run(1e9);
    const na = D.e_audio_take();
    if (na) {
      const pcm = new Int16Array(D.memory.buffer, D.e_audio(), na).slice();
      postMessage({ t: 'audio', rate: 48000, pcm }, [pcm.buffer]);
    }
    const rp = D.e_dspw_out(), rn = D.e_dspw_out_len(), buf = new Uint8Array(D.memory.buffer, rp, rn).slice();
    postMessage({ t: 'dsp-reply', buf }, [buf.buffer]);
  } else if (d.t === 'rx' || d.t === 'mic') {
    const max = D.e_ain_max();
    for (let i = 0; i < d.pcm.length; i += max) {
      const n = Math.min(max, d.pcm.length - i);
      new Int16Array(D.memory.buffer, D.e_ain_buf(), n).set(d.pcm.subarray(i, i + n));
      D.e_ain_push(n);
    }
  }
}

// A blank microSD card: MBR + one FAT32 partition, as tools/sd_image.py makes it (partition at sector 8192, type 0x0C,
// 32 KiB clusters over 2 GiB, two FATs, root directory in cluster 2, FSInfo in sector 1, backup boot sector in 6).
// Returns [byte offset, Uint8Array] pieces; everything else on the card is zero.
function blankCard(size) {
  const SECTOR = 512, PART = 8192, RSVD = 32, NFATS = 2;
  const total = size / SECTOR - PART, spc = size > 2 ** 31 ? 64 : 8;
  const fatsz = Math.ceil((total - RSVD) / Math.floor((256 * spc + NFATS) / 2));
  const clusters = Math.floor((total - RSVD - NFATS * fatsz) / spc);
  if (clusters < 65525) throw new Error('card too small for FAT32');
  const mbr = new Uint8Array(SECTOR), mv = new DataView(mbr.buffer);
  mbr.set([0x00, 0xFE, 0xFF, 0xFF, 0x0C, 0xFE, 0xFF, 0xFF], 446);
  mv.setUint32(454, PART, true); mv.setUint32(458, total, true);
  mbr[510] = 0x55; mbr[511] = 0xAA;
  const bs = new Uint8Array(SECTOR), bv = new DataView(bs.buffer);
  const ascii = (o, t) => { for (let i = 0; i < t.length; i++) bs[o + i] = t.charCodeAt(i); };
  bs.set([0xEB, 0x58, 0x90]); ascii(3, 'MSWIN4.1');
  bv.setUint16(11, SECTOR, true); bs[13] = spc; bv.setUint16(14, RSVD, true); bs[16] = NFATS; bs[21] = 0xF8;
  bv.setUint16(24, 63, true); bv.setUint16(26, 255, true); bv.setUint32(28, PART, true); bv.setUint32(32, total, true);
  bv.setUint32(36, fatsz, true); bv.setUint32(44, 2, true); bv.setUint16(48, 1, true); bv.setUint16(50, 6, true);
  bs[64] = 0x80; bs[66] = 0x29; bv.setUint32(67, 0x74D74D74, true); ascii(71, 'NO NAME    '); ascii(82, 'FAT32   ');
  bs[510] = 0x55; bs[511] = 0xAA;
  const fs = new Uint8Array(SECTOR), fv = new DataView(fs.buffer);
  fv.setUint32(0, 0x41615252, true); fv.setUint32(484, 0x61417272, true); fv.setUint32(488, clusters - 1, true);
  fv.setUint32(492, 3, true); fv.setUint32(508, 0xAA550000, true);
  const fat = new Uint8Array(12), tv = new DataView(fat.buffer);
  tv.setUint32(0, 0x0FFFFFF8, true); tv.setUint32(4, 0x0FFFFFFF, true); tv.setUint32(8, 0x0FFFFFFF, true);   // root: cluster 2
  const p = PART * SECTOR, out = [[0, mbr], [p, bs], [p + SECTOR, fs], [p + 6 * SECTOR, bs], [p + 7 * SECTOR, fs]];
  for (let i = 0; i < NFATS; i++) out.push([p + (RSVD + i * fatsz) * SECTOR, fat]);
  return out;
}
const CARD_CHUNK = 65536;
function cardWrite(off, bytes) {      // into the engine's sparse card, marked for the next save
  for (let done = 0; done < bytes.length;) {
    const i = Math.floor((off + done) / CARD_CHUNK), o = (off + done) % CARD_CHUNK, n = Math.min(CARD_CHUNK - o, bytes.length - done);
    const at = E.e_card_chunk(i, 1);  // may grow the memory: take the pointer before the buffer
    new Uint8Array(E.memory.buffer, at, CARD_CHUNK).set(bytes.subarray(done, done + n), o);
    E.e_card_mark(i);
    done += n;
  }
}
function cardTake() {                 // the chunks the radio (or the formatter) wrote since the last save
  const out = [], n = E.e_card_nchunk();
  for (let i = 0; i < n; i++) {
    if (E.e_card_take_dirty(i)) { const at = E.e_card_chunk(i, 0); out.push([i, new Uint8Array(E.memory.buffer, at, CARD_CHUNK).slice().buffer]); }
  }
  return out;
}

onmessage = async ({ data: d }) => {
  if (d.t === 'dsp-role' || dspRole) {
    // messages are handled in order even while the wasm is still being made
    dspQueue = dspQueue.then(async () => {
      if (d.t === 'dsp-role') { dspRole = true; D = E = await instantiate(); D._initialize?.(); return; }
      dspRoleMessage(d);
    }).catch(e => postMessage({ t: 'error', text: String(e && e.message || e) }));
    if (d.t === 'dsp-role') dspRole = true;
    return;
  }
  try {
    switch (d.t) {
    case 'load': {
      if (E) throw new Error('already loaded: start a new worker for another image');
      E = await instantiate();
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
      // microSD card (optional): {size (bytes, a power of 2, default 4 GiB), chunks: [[index, ArrayBuffer of 64 KB], ...]};
      // no chunks = a blank FAT32 card. 'saved' then carries the chunks written since the last save
      if (d.card) {
        const size = d.card.size || 2 ** 32;
        if (E.e_card_new(size / 2 ** 20)) throw new Error('cannot make the microSD card');
        const chunks = d.card.chunks || [];
        for (const [i, b] of chunks) { const at = E.e_card_chunk(i, 1); new Uint8Array(E.memory.buffer, at, CARD_CHUNK).set(new Uint8Array(b).subarray(0, CARD_CHUNK)); }
        if (!chunks.length) for (const [off, bytes] of blankCard(size)) cardWrite(off, bytes);
      }
      // DSP (sound) only when asked: it costs speed. In a second worker unless {dspLocal: true} or none can be made
      if (dsp && !d.dspLocal) dspWorker = startDspWorker();
      const rc = E.e_load(p, src.length, radio === 'thd75' ? 1 : 0, dspWorker ? 2 : d.dsp ? 1 : 0);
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
    case 'encoder':   // both radios: GP6[10]/[11] (the TH-D75 takes half a quadrature cycle per detent, thd74.c)
      qom('/machine/gpio', 'encoder', String(d.steps | 0));
      break;
    case 'ptt': gpio = d.down ? gpio & ~GPIO_PTT : gpio | GPIO_PTT; setGpio(); break;
    case 'power': gpio = d.down ? gpio & ~GPIO_POWER : gpio | GPIO_POWER; setGpio(); break;
    case 'pause': paused = true; break;
    case 'resume': paused = false; last = performance.now(); debt = 0; break;
    case 'speed': maxSpeed = !!d.max; break;
    case 'save': {
      const f = new Uint8Array(E.memory.buffer, E.e_flash(), E.e_flash_size()).slice();
      const card = E.e_card_nchunk() ? cardTake() : undefined;
      postMessage({ t: 'saved', settings: f.buffer, card }, [f.buffer, ...(card || []).map(c => c[1])]);
      break;
    }
    // v is 0..200 (the page/engine contract); the volume knob is the ADC's channel 3, 0..255 as emu/panel/panel.py
    case 'volume': qom('/machine/adc', 'ch3', String(Math.round(Math.max(0, Math.min(200, +d.v || 0)) * 255 / 200))); break;
    // audio in (Int16Array, 48 kHz mono) into the DSP's McASP0 AXR0 slot 0 (band A's FM detector output, and the
    // mic while transmitting), as the desktop panel's mic; needs the DSP (sound on). 'rx' also opens band A's squelch
    // (ADC ch6, noise, 0x20 = signal) while it plays, and closes it (0x80) 0.2 s after the last sample
    case 'rx': case 'mic': {
      if (!dsp || !d.pcm || !d.pcm.length) break;
      const pcm = d.pcm instanceof Int16Array ? d.pcm : new Int16Array(d.pcm);
      if (dspWorker) {
        // the DSP worker queues it (at most 2 s); the squelch here follows the same estimate
        dspWorker.postMessage({ t: d.t, pcm }, [pcm.buffer]);
        if (d.t === 'rx') {
          const now = E.e_virtual_us(), end = Math.max(rxUntil ? rxUntil - 200000 : now, now);
          if (!rxUntil) qom('/machine/adc', 'ch6', '0x20');
          rxUntil = Math.min(end + pcm.length * 1e6 / 48000, now + 2e6) + 200000;
        }
        break;
      }
      const max = E.e_ain_max();
      let queued = 0;
      for (let i = 0; i < pcm.length; i += max) {
        const n = Math.min(max, pcm.length - i);
        new Int16Array(E.memory.buffer, E.e_ain_buf(), n).set(pcm.subarray(i, i + n));
        queued = E.e_ain_push(n);
      }
      if (d.t === 'rx') {
        if (!rxUntil) qom('/machine/adc', 'ch6', '0x20');
        rxUntil = E.e_virtual_us() + queued * 1e6 / 48000 + 200000;
      }
      break;
    }
    default: throw new Error('unknown message ' + d.t);
    }
  } catch (e) {
    postMessage({ t: 'error', text: String(e && e.message || e) });
  }
};
