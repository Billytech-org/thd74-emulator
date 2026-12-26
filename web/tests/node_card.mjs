// SPDX-License-Identifier: GPL-2.0-or-later
// The engine worker (web/engine/dist/thd7x-worker.js) in Node with stub worker globals: load an image with a blank
// microSD card, run flat out, 'save', and check that the radio wrote to the card (its root directory gains entries).
// Then load the saved chunks into a second worker and check that the card is the one the first left.
//   node web/tests/node_card.mjs READY_IMAGE [SECONDS]
// READY_IMAGE: a radio image after its first boot (outside the repository). Prints PASS or FAIL.
import fs from 'node:fs';
import vm from 'node:vm';
const [imgPath, secsS] = process.argv.slice(2);
const secs = +(secsS || 25);
const src = fs.readFileSync(new URL('../engine/dist/thd7x-worker.js', import.meta.url), 'utf8');

function startWorker() {
  const inbox = [];
  const ctx = { console, setInterval, clearInterval, setTimeout, clearTimeout, performance, WebAssembly, URL, Blob,
                TextDecoder, TextEncoder, atob, Date, Math, MessageChannel, Uint8Array, Int16Array };
  ctx.self = ctx;
  ctx.onmessage = null;
  ctx.postMessage = (m) => inbox.push(m);
  vm.createContext(ctx);
  vm.runInContext(src, ctx);
  const send = (d) => ctx.onmessage({ data: d });
  const wait = async (pred, ms) => {
    for (const t0 = Date.now(); Date.now() - t0 < ms;) {
      const i = inbox.findIndex(pred);
      if (i >= 0) return inbox.splice(i, 1)[0];
      const e = inbox.find(m => m.t === 'error');
      if (e) throw new Error(e.text);
      await new Promise(r => setTimeout(r, 50));
    }
    throw new Error('timeout');
  };
  return { send, wait, inbox, ctx };
}

// the FAT32 root directory of a card given as 64 KB chunks: [name, attr] of its entries
function rootEntries(chunks) {
  const C = 65536, map = new Map(chunks.map(([i, b]) => [i, new Uint8Array(b)]));
  const rd = (off, n) => { const out = new Uint8Array(n); for (let k = 0; k < n; k++) { const c = map.get(Math.floor((off + k) / C)); out[k] = c ? c[(off + k) % C] : 0; } return out; };
  const dv = (u) => new DataView(u.buffer);
  const start = dv(rd(454, 4)).getUint32(0, true) * 512, bs = rd(start, 512), v = dv(bs);
  const bps = v.getUint16(11, true), spc = bs[13], rsvd = v.getUint16(14, true), nf = bs[16];
  const fatsz = v.getUint32(36, true), rootc = v.getUint32(44, true);
  const root = rd(start + (rsvd + nf * fatsz) * bps + (rootc - 2) * spc * bps, spc * bps), out = [];
  for (let i = 0; i < root.length && root[i]; i += 32) {
    if (root[i] === 0xE5 || root[i + 11] === 0x0F) continue;
    out.push([String.fromCharCode(...root.subarray(i, i + 11)), root[i + 11]]);
  }
  return out;
}

const image = fs.readFileSync(imgPath);
let ok = true;
const w = startWorker();
w.send({ t: 'load', image: image.buffer.slice(image.byteOffset, image.byteOffset + image.length), card: {} });
await w.wait(m => m.t === 'ready', 60000);
w.send({ t: 'speed', max: true });
for (;;) {
  const s = await w.wait(m => m.t === 'stat', 60000);
  if (s.vtime >= secs) break;
}
w.send({ t: 'save' });
const saved = await w.wait(m => m.t === 'saved', 30000);
const chunks = saved.card || [];
const ents = rootEntries(chunks);
console.log(`card: ${chunks.length} chunks written (formatter + radio), root entries ${ents.length} (${ents.filter(e => e[1] & 0x10).length} folders)`);
if (!ents.some(e => e[1] & 0x10)) { console.log('FAIL: the radio made no folder on the card'); ok = false; }
w.send({ t: 'save' });
const again = await w.wait(m => m.t === 'saved', 30000);
console.log(`second save right after: ${(again.card || []).length} chunks (only what changed since)`);
w.ctx.clearInterval && w.send({ t: 'pause' });

// a second radio with the saved card: the root directory is there before the radio runs
const w2 = startWorker();
w2.send({ t: 'load', image: image.buffer.slice(image.byteOffset, image.byteOffset + image.length), card: { chunks } });
await w2.wait(m => m.t === 'ready', 60000);
w2.send({ t: 'speed', max: true });
for (;;) {
  const s = await w2.wait(m => m.t === 'stat', 60000);
  if (s.vtime >= secs) break;
}
w2.send({ t: 'save' });
const s2 = await w2.wait(m => m.t === 'saved', 30000);
const merged = new Map(chunks);
for (const [i, b] of s2.card || []) merged.set(i, b);
const ents2 = rootEntries([...merged]);
console.log(`second radio on the saved card: ${(s2.card || []).length} chunks rewritten, root entries ${ents2.length}`);
if (ents2.length !== ents.length || ents2.some((e, i) => e[0] !== ents[i][0])) { console.log('FAIL: the root directory changed on the second run'); ok = false; }
console.log(ok ? 'PASS' : 'FAIL');
process.exit(ok ? 0 : 1);
