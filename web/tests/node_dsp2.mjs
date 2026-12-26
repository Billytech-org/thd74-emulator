// SPDX-License-Identifier: GPL-2.0-or-later
// The remote DSP (second worker) checked in Node without workers: two instances of the engine wasm, the ARM one
// made with e_load(..., dsp = 2) and a DSP one fed its messages in lock-step (or, with mode 1, the DSP in the
// same instance as before). Prints the speaker RMS per second and the time taken by each side.
//   node web/tests/node_dsp2.mjs ENGINE.wasm IMAGE SECS MODE(1|2) [TONE.raw@SECS] [OUT.raw]
import fs from 'node:fs';
const [wasmPath, imgPath, secsS, modeS, toneArg, outPath] = process.argv.slice(2);
const secs = +secsS, mode = +modeS, every = +(process.env.PUMP_MS || 1);
const module = await WebAssembly.compile(fs.readFileSync(wasmPath));
async function inst() {
  let E;
  const view = () => new DataView(E.memory.buffer);
  const impl = {
    fd_write(fd, iovs, n, nw) { const v = view(); let t = 0; for (let i = 0; i < n; i++) { const p = v.getUint32(iovs + 8 * i, true), l = v.getUint32(iovs + 8 * i + 4, true); process.stderr.write(Buffer.from(E.memory.buffer, p, l)); t += l; } v.setUint32(nw, t, true); return 0; },
    clock_time_get(id, prec, out) { view().setBigUint64(out, BigInt(Math.round(performance.now() * 1e6)), true); return 0; },
    clock_res_get(id, out) { view().setBigUint64(out, 1000n, true); return 0; },
    random_get(b, l) { return 0; },
    environ_sizes_get(c, s) { const v = view(); v.setUint32(c, 0, true); v.setUint32(s, 0, true); return 0; },
    environ_get() { return 0; },
    args_sizes_get(c, s) { const v = view(); v.setUint32(c, 0, true); v.setUint32(s, 0, true); return 0; },
    args_get() { return 0; }, fd_prestat_get() { return 8; }, proc_exit(c) { throw new Error('exit ' + c); },
  };
  const imp = {};
  for (const i of WebAssembly.Module.imports(module)) (imp[i.module] ??= {})[i.name] = impl[i.name] || (() => 52);
  E = (await WebAssembly.instantiate(module, imp)).exports;
  E._initialize?.();
  return E;
}
const A = await inst();
const D = mode === 2 ? await inst() : A;
const img = fs.readFileSync(imgPath);
const p = A.e_alloc(img.length);
new Uint8Array(A.memory.buffer, p, img.length).set(img);
A.e_set_rtc(1.7e9);
if (A.e_load(p, img.length, -1, mode)) throw new Error('load');
const qom = (path, prop, val) => { const s = new TextEncoder().encode(`${path}\0${prop}\0${val}\0`); new Uint8Array(A.memory.buffer, A.e_str(), s.length).set(s); if (A.e_qom_set()) throw new Error('qom'); };
let tone = null, toneAt = 0;
if (toneArg) { const [f, at] = toneArg.split('@'); tone = new Int16Array(fs.readFileSync(f).buffer.slice(0)); toneAt = +at; }
const bufA = mode === 2 ? A.e_alloc(1 << 20) : 0, bufD = mode === 2 ? D.e_alloc(2 << 20) : 0;
const out = []; let tA = 0, tD = 0, tIn = 0, tRun = 0, tOut = 0, msgs = 0, bytesTo = 0, bytesFrom = 0, toneOn = false, toneUntil = 0;
let gpio = 0x8800A080;
const setGpio = () => qom('/machine/gpio', 'in0', '0x' + (gpio >>> 0).toString(16));
let sec = 0, ss = 0, sn = 0;
for (let ms = 0; ms < secs * 1000; ms++) {
  if (ms === 500) { gpio &= ~0x80000000; setGpio(); }
  if (ms === 2500) { gpio |= 0x80000000; setGpio(); }
  if (tone && !toneOn && ms >= toneAt * 1000) {
    toneOn = true; qom('/machine/adc', 'ch6', '0x20');
    const max = D.e_ain_max();
    for (let i = 0; i < tone.length; i += max) { const n = Math.min(max, tone.length - i); new Int16Array(D.memory.buffer, D.e_ain_buf(), n).set(tone.subarray(i, i + n)); D.e_ain_push(n); }
    toneUntil = ms + Math.min(2000, tone.length / 48) + 200;   // the engine keeps 2 s
  }
  if (toneOn && toneUntil && ms >= toneUntil) { qom('/machine/adc', 'ch6', '0x80'); toneUntil = 0; }
  let t0 = performance.now();
  A.e_run(1000);
  tA += performance.now() - t0;
  if (mode === 2 && (ms + 1) % every === 0) {
    const op = A.e_dsp_out();
    if (op) {
      const n = A.e_dsp_out_len();
      if (n > 2 << 20) throw new Error('message too big ' + n);
      new Uint8Array(D.memory.buffer, bufD, n).set(new Uint8Array(A.memory.buffer, op, n));
      A.e_dsp_sent(); bytesTo += n; msgs++;
      t0 = performance.now();
      if (D.e_dspw_in(bufD, n)) throw new Error('dspw_in');
      const t1 = performance.now();
      D.e_dspw_run(1e9);
      const t2 = performance.now();
      const rp = D.e_dspw_out(), rn = D.e_dspw_out_len();
      tIn += t1 - t0; tRun += t2 - t1; tOut += performance.now() - t2;
      tD += performance.now() - t0;
      if (rn > 1 << 20) throw new Error('reply too big ' + rn);
      new Uint8Array(A.memory.buffer, bufA, rn).set(new Uint8Array(D.memory.buffer, rp, rn));
      A.e_dsp_in(bufA, rn); bytesFrom += rn;
    }
  }
  const na = D.e_audio_take();
  if (na) { const pcm = new Int16Array(D.memory.buffer, D.e_audio(), na).slice(); out.push(pcm); for (const x of pcm) { ss += x * x; sn++; } }
  if ((ms + 1) % 1000 === 0) { sec++; console.log(`t=${sec}s speaker RMS ${sn ? Math.round(Math.sqrt(ss / sn)) : '-'} samples ${sn}`); ss = 0; sn = 0; }
}
console.log(`DSP side: in ${(tIn/1000).toFixed(2)} s, run ${(tRun/1000).toFixed(2)} s, out ${(tOut/1000).toFixed(2)} s`);
console.log(`mode ${mode}: ARM ${(tA / 1000).toFixed(1)} s, DSP side ${(tD / 1000).toFixed(1)} s, ${msgs} messages, ${(bytesTo / 1024).toFixed(0)} KB to the DSP, ${(bytesFrom / 1024).toFixed(0)} KB back` +
  (mode === 2 ? `, DSP cycle ${D.e_dspw_cycle()}, ext reads ${D.e_dspw_ext_reads()}, given up ${A.e_dsp_given_ms().toFixed(0)} ms, muted frames ${D.e_dspw_muted()}, CHIPSIG ops in/out(sets) ${Math.floor(D.e_dspw_ops()/1e6)}/${D.e_dspw_ops()%1e6}` : ''));
if (outPath) fs.writeFileSync(outPath, Buffer.concat(out.map(a => Buffer.from(a.buffer))));
