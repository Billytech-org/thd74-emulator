// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic-fixture tests of web/importer/thd7x_import.js: no Kenwood bytes. Builds fake updaters (random segment
// contents, the real container format and check formulas) for both radios and checks decode, checks, refusals.
//   node web/tests/importer_fixtures.mjs
import { createRequire } from 'module';
import crypto from 'crypto';
const require = createRequire(import.meta.url);
const I = require(new URL('../importer/thd7x_import.js', import.meta.url).pathname);
const { sum16 } = I._internal;
let fails = 0;
const ok = (c, what) => { console.log((c ? 'ok   ' : 'FAIL ') + what); if (!c) fails++; };

// the updater's line encoding (inverse of decode): one running key, c = d = 39, odd bytes inverted
function encoder() {
  let c = 39;
  return (first, bytes) => {
    let s = first;
    bytes.forEach((p, i) => { const k = i + 1; const v = ((p + c) & 0xFF) ^ (k & 1 ? 0xFF : 0); s += v.toString(16).padStart(2, '0').toUpperCase(); c = (c + 39) & 0xFF; });
    return s;
  };
}
const txt = s => Array.from(s, x => x.charCodeAt(0));
function records(data) {              // Intel-HEX-like records: type 4 (block), type 0 (32 bytes), type 1 (end)
  const out = [], rec = (typ, a, body) => { const p = [body.length, a >> 8, a & 0xFF, typ, ...body]; let s = 0; for (const x of p) s += x; p.push((-s) & 0xFF); return p; };
  for (let o = 0; o < data.length; o += 32) {
    if (!(o & 0xFFFF)) out.push(rec(4, 0, [o >> 24 & 0xFF, o >> 16 & 0xFF]));
    const chunk = data.subarray(o, o + 32);
    if (chunk.some(x => x !== 0xFF)) out.push(rec(0, o & 0xFFFF, [...chunk]));
  }
  out.push(rec(1, 0, []));
  return out;
}
function fakeUpdater(model, opt = {}) {
  const M = I.MODELS[model], seg = {};
  const FW = 0x60200000, IMG = 0x60600000, DSP = 0x60E00000, CHK = 0x60200062, BANNER = 0x60200040;
  for (const [sa, , dl] of M.layout) {
    const d = new Uint8Array(dl).fill(0xFF);
    if (sa !== CHK && sa !== BANNER) crypto.randomFillSync(d.subarray(0, Math.min(dl, 0x20000)));
    seg[sa] = d;
  }
  seg[FW].fill(0xFF, 0x40, 0x64);
  seg[FW].set(txt(M.header), 0x80);
  seg[BANNER].set(txt('test banner, not a radio........'));
  const hdr = {};
  for (const [sa, , dl, cl] of M.layout) {
    const ca = sum16(seg[sa], cl || 0x10000);
    hdr[sa] = { CA: ca, CB: ca };
  }
  const full = seg[FW].slice(); full.set(seg[BANNER].subarray(0, 0x20), 0x40);
  hdr[FW] = { CA: sum16(seg[FW], 0x280000), CB: sum16(full, 0x280000) };
  const fc = (hdr[FW].CB + hdr[IMG].CA + hdr[DSP].CA) & 0xFFFF;
  seg[CHK].set([fc & 0xFF, fc >> 8]);
  hdr[CHK] = { CA: sum16(seg[CHK], 0x10000) }; hdr[CHK].CB = hdr[CHK].CA;
  hdr[BANNER] = { CA: sum16(seg[BANNER], 0x10000) }; hdr[BANNER].CB = hdr[BANNER].CA;
  if (opt.badSum) hdr[IMG].CA ^= 1;
  const e = encoder(), lines = [e('$', txt('#HV=0')), e('$', txt(`#FV="${opt.version || M.version}.000"`)), e('$', txt(`#FC=${fc.toString(16).toUpperCase()}`))];
  for (const [sa, et, dl, cl, el] of M.layout) {
    lines.push(e('$', txt('$ST')));
    const h = { SA: '0x' + sa.toString(16).toUpperCase(), ET: String(et), DL: '0x' + dl.toString(16), CL: '0x' + cl.toString(16),
      EL: '0x' + el.toString(16), CA: '0x' + hdr[sa].CA.toString(16), CB: '0x' + hdr[sa].CB.toString(16) };
    for (const [k, v] of Object.entries(h)) lines.push(e('$', txt(`$${k}=${v}`)));
    for (const r of records(seg[sa])) lines.push(e(':', r));
  }
  const res = new TextEncoder().encode(lines.join('\r\n'));
  const mark = txt(opt.mark || M.mark), n = res.length;
  const exe = new Uint8Array(0x400 + mark.length + 1 + 4 + n + 16);
  exe.set(txt('MZ fake container'), 0);
  exe.set(mark, 0x400); exe.set([n & 0xFF, n >> 8 & 0xFF, n >> 16 & 0xFF, n >>> 24], 0x400 + mark.length + 1);
  exe.set(res, 0x400 + mark.length + 5);
  return exe;
}
async function refused(p, re, what) {
  try { await p; ok(false, what + ' (accepted)'); } catch (e) { ok(re.test(e.message), `${what}: "${e.message}"`); }
}

for (const model of ['TH-D74', 'TH-D75']) {
  const t0 = Date.now();
  const r = await I.importUpdater(fakeUpdater(model));
  ok(r.model === model && r.kind === 'modified' && r.image.length === 32 << 20, `${model} fake updater: decoded, checked, kind ${r.kind} (${Date.now() - t0} ms)`);
  ok(String.fromCharCode(...r.image.subarray(0x200080, 0x200090)) === I.MODELS[model].header, `${model}: firmware header at flash 0x200080`);
  ok(r.machine === (model === 'TH-D75' ? 'thd75' : 'thd74'), `${model}: machine ${r.machine}`);
  await refused(I.importUpdater(fakeUpdater(model, { badSum: true })), /check value/, `${model} wrong check value refused`);
  await refused(I.importUpdater(fakeUpdater(model, { version: 'V1.00' })), /runs V1\.(11|03) only/, `${model} other version refused`);
}
await refused(I.importUpdater(new TextEncoder().encode('MZ just some program')), /not a TH-D74 or TH-D75 firmware updater/, 'unrelated file refused');
await refused(I.importUpdater(fakeUpdater('TH-D74', { mark: 'TH-D7X Firmware Updater' })), /not a TH-D74 or TH-D75/, 'unknown mark refused');
console.log(fails ? `RESULT FAIL (${fails})` : 'RESULT PASS');
process.exit(fails ? 1 : 0);
