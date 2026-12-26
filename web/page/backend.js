// SPDX-License-Identifier: GPL-2.0-or-later
// The web page's backend: the desktop panel's page script (emu/panel/static/panel.js, unchanged) talks HTTP to
// panel.py; in the one-file web version this layer answers the same requests in the page itself, from the engine
// worker (web/engine/worker.js), the importer (web/importer/thd7x_import.js) and IndexedDB. Nothing leaves the
// page: the page's CSP has connect-src 'none'.
//   GET /api/state, /api/frame?since=N, /api/audio; POST /api/start|stop|reset|delete|key|volume|encoder|import|mic
//   GET /art/... (inlined artwork, window.THD7X_ART)
(() => {
'use strict';
const RADIO = document.documentElement.dataset.radio === 'd75' ? 'd75' : 'd74';
const MODEL = RADIO === 'd75' ? 'TH-D75' : 'TH-D74', VERSION = RADIO === 'd75' ? 'V1.03' : 'V1.11';
const ART = window.THD7X_ART || {};
const STEPS = [{ key: 'check', label: 'Checking the file' }, { key: 'decode', label: 'Decoding the firmware' },
  { key: 'build', label: 'Building the emulator image' }, { key: 'ready', label: 'Ready' }];
const LABELS = { stock: `Stock firmware (${VERSION})`, frank: 'Frank Mode' };
const KIND_TEXT = { stock: `the stock Kenwood ${VERSION} updater`, frank: `a FrankenVerter-patched ${VERSION} updater`,
  modified: `a modified ${VERSION} updater (not stock, and not only FrankenVerter's changes)` };
const SAVE_EVERY = 20000;        // ms between settings saves while the firmware writes its flash
// Sound needs the DSP simulator, which costs speed: on with ?sound=1 in the page address (or localStorage
// thd7x-sound = 1). The engine then gives the DSP what time is left, so the radio keeps real time; the state's
// audio.rate is the measured sample rate (48000 = sound at real time; panel.js shows "sound 0.62x" below 0.95).
const SOUND = /[?&#]sound=1\b/.test(location.href) || (() => { try { return localStorage.getItem('thd7x-sound') === '1'; } catch (e) { return false; } })();
let audioRate = 48000, engine = {};   // engine: the worker's last stat (speed, virtual time, DSP share)
let audioLevel = 0;            // speaker RMS (s16), smoothed over the last audio messages

// ------------------------------------------------------------------------------------------------ IndexedDB
// 'images': the imported images with their settings; 'card' (version 2): the radio's microSD card in 64 KB chunks,
// keys "d74/INDEX" (one card per radio, kept when an image is reset or deleted)
const DB = new Promise((ok, bad) => {
  const r = indexedDB.open('thd7x-emulator', 2);
  r.onupgradeneeded = () => {
    const names = r.result.objectStoreNames;
    if (!names.contains('images')) r.result.createObjectStore('images', { keyPath: 'id' });
    if (!names.contains('card')) r.result.createObjectStore('card');
  };
  r.onsuccess = () => ok(r.result); r.onerror = () => bad(r.error);
});
const tx = async (mode, fn, store = 'images') => { const db = await DB; return new Promise((ok, bad) => {
  const t = db.transaction(store, mode), s = t.objectStore(store), r = fn(s);
  t.oncomplete = () => ok(r && r.result); t.onerror = () => bad(t.error); }); };
// microSD card: on unless ?card=0 (or localStorage thd7x-card = 0)
const CARD = !/[?&#]card=0\b/.test(location.href) && (() => { try { return localStorage.getItem('thd7x-card') !== '0'; } catch (e) { return true; } })();
const CARD_KEYS = IDBKeyRange.bound(`${RADIO}/`, `${RADIO}/\uffff`);
async function cardLoad() {
  const keys = await tx('readonly', s => s.getAllKeys(CARD_KEYS), 'card');
  const vals = await tx('readonly', s => s.getAll(CARD_KEYS), 'card');
  return keys.map((k, i) => [+String(k).split('/')[1], vals[i]]);
}
const cardPut = chunks => tx('readwrite', s => { for (const [i, b] of chunks) s.put(b, `${RADIO}/${i}`); }, 'card');
const dbGet = id => tx('readonly', s => s.get(id));
const dbPut = rec => tx('readwrite', s => s.put(rec));
const dbDel = id => tx('readwrite', s => s.delete(id));
const dbList = () => tx('readonly', s => s.getAll());   // whole records: fine for a handful of 32 MiB images

// -------------------------------------------------------------------------------------------------- state
let images = [];                 // [{name, label, kind}] of this radio
let worker = null, phase = 'off', mode = null, started = 0, readyAt = 0, error = '', ptt = false;
let frame = null, seq = 0, frameWaiters = [], dirty = false, lastSave = 0, saving = null;
let audioSinks = new Set();
const importer = { running: false, log: [], result: null, error: '', available: true, file: '', steps: STEPS, step: null,
  fraction: 0, seconds: 0, boot_expected: 30, kind: null, elapsed: 0, started: 0 };

async function loadList() {
  const all = (await dbList()).filter(r => r.radio === RADIO);
  images = all.map(r => ({ name: r.name, label: r.label, kind: r.kind, imported: true }));
}
function state() {
  return { phase, mode: phase === 'off' ? null : mode, elapsed: phase === 'off' ? 0 : Math.round((Date.now() - started) / 1000),
    boot_secs: readyAt ? Math.round((readyAt - started) / 1000) : 0, seq, error, ptt,
    audio: { streaming: audioSinks.size > 0 && phase !== 'off', rate: SOUND ? audioRate : 0, mic_samples: 0, sound: SOUND, level: Math.round(audioLevel) },
    images, platform: 'web', engine,
    importer: { ...importer, elapsed: importer.running ? Math.round((Date.now() - importer.started) / 1000) : 0 } };
}

// ------------------------------------------------------------------------------------------------- engine
function onWorker({ data: d }) {
  if (d.t === 'frame') {
    frame = d.rgb; seq++;
    for (const w of frameWaiters.splice(0)) w();
  } else if (d.t === 'ready') {
    phase = 'ready'; readyAt = Date.now();
  } else if (d.t === 'stat') {
    if (d.dirty) dirty = true;
    if (d.dsp && d.audioRate) audioRate = d.audioRate;
    engine = { speed: d.speed, vtime: d.vtime, dsp: d.dsp, dspShare: d.dspShare, audioRate: d.audioRate, dspWorker: d.dspWorker, dspGivenMs: d.dspGivenMs };
    if (dirty && Date.now() - lastSave > SAVE_EVERY) save();
  } else if (d.t === 'saved') {
    const rec = saving; saving = null;
    if (rec) { rec.settings = d.settings; dbPut(rec).catch(e => { error = 'settings not saved: ' + e; }); }
    if (d.card && d.card.length) cardPut(d.card).catch(e => { error = 'microSD card not saved: ' + e; });
  } else if (d.t === 'audio') {
    let e = 0;
    for (let i = 0; i < d.pcm.length; i++) e += d.pcm[i] * d.pcm[i];
    if (d.pcm.length) audioLevel = audioLevel * 0.8 + 0.2 * Math.sqrt(e / d.pcm.length);   // speaker RMS, smoothed
    const b = new Uint8Array(d.pcm.buffer, d.pcm.byteOffset, d.pcm.byteLength);
    for (const s of audioSinks) { try { s.enqueue(b.slice()); } catch (e) { audioSinks.delete(s); } }
  } else if (d.t === 'firstboot') {
    if (d.done) { dirty = true; save(); }      // keep the settings store the first boot wrote
  } else if (d.t === 'error') {
    error = d.text; console.warn('[engine]', d.text);
  }
}
async function save() {
  if (!worker || saving || !mode) return;
  lastSave = Date.now(); dirty = false;
  saving = await dbGet(`${RADIO}/${mode}`);
  if (saving) worker.postMessage({ t: 'save' });
}
const WORKER_URL = (() => {
  const el = document.getElementById('thd7x-worker');
  return el ? URL.createObjectURL(new Blob([el.textContent], { type: 'text/javascript' })) : null;
})();
async function start(name) {
  await stop();
  const rec = await dbGet(`${RADIO}/${name}`);
  if (!rec) throw new Error(`no image "${name}"`);
  worker = new Worker(WORKER_URL);
  worker.onmessage = onWorker;
  mode = name; phase = 'booting'; started = Date.now(); readyAt = 0; error = ''; dirty = false; lastSave = Date.now();
  const card = CARD ? { chunks: await cardLoad() } : undefined;   // no chunks yet: the worker makes a blank card
  worker.postMessage({ t: 'load', image: rec.image, settings: rec.settings || undefined, card,
                       machine: RADIO === 'd75' ? 'thd75' : 'thd74', dsp: SOUND });
}
async function stop() {
  if (!worker) return;
  const w = worker;
  if (dirty) {                   // keep what the radio wrote
    await save();
    for (let i = 0; i < 40 && saving; i++) await new Promise(r => setTimeout(r, 50));
  }
  w.terminate(); worker = null; phase = 'off'; frame = null;
}

// ------------------------------------------------------------------------------------------------- import
async function doImport(file, name) {
  Object.assign(importer, { running: true, log: [`Reading ${name}…`], result: null, error: '', file: name, step: 'check',
    fraction: 0, kind: null, started: Date.now() });
  try {
    const r = await THD7X_IMPORT.importUpdater(file, { progress: (step, f) => {
      importer.step = step === 'unzip' ? 'check' : step; importer.fraction = f || 0; } });
    if (r.model !== MODEL) throw new Error(`This is a ${r.model} updater; this page is the ${MODEL} emulator.`);
    importer.kind = { key: r.kind, text: KIND_TEXT[r.kind] };
    importer.log.push(`${r.model} ${r.version}: ${KIND_TEXT[r.kind]}`);
    for (const p of (r.detail && r.detail.outsideWindows) || []) importer.log.push('  ' + p);
    const stem = (name.replace(/\.[^.]*$/, '').replace(/[^A-Za-z0-9_-]+/g, '-').replace(/^[-_]+|[-_]+$/g, '').slice(0, 48)) || r.kind;
    const id = r.kind === 'stock' ? 'stock' : stem.toLowerCase() === 'stock' ? stem + '-patched' : stem;
    const label = LABELS[id] || (r.kind === 'frank' ? `Frank Mode (${stem})` : `Modified ${VERSION} (${stem})`);
    await dbPut({ id: `${RADIO}/${id}`, radio: RADIO, name: id, label, kind: r.kind, image: r.image.buffer, settings: null });
    await loadList();
    importer.step = 'ready'; importer.result = { name: id, label };
    importer.log.push(`Saved in this browser as "${label}". Its first start writes the radio's settings store.`);
    importer.running = false;
    await start(id);
  } catch (e) {
    importer.error = String(e && e.message || e); importer.log.push(importer.error); importer.running = false;
  }
}

// --------------------------------------------------------------------------------------------- the routes
const json = (o, status = 200) => new Response(JSON.stringify(o), { status, headers: { 'Content-Type': 'application/json' } });
async function route(method, path, query, init) {
  if (method === 'GET') {
    if (path === '/api/state') return json(state());
    if (path === '/api/frame') {
      const since = +(new URLSearchParams(query).get('since') ?? -1);
      if (seq === since || !frame) await new Promise(r => { frameWaiters.push(r); setTimeout(r, 1000); });
      if (!frame || seq === since) return new Response(null, { status: 204, headers: { 'X-Seq': String(seq) } });
      return new Response(frame.slice(), { status: 200, headers: { 'X-Seq': String(seq), 'Content-Type': 'application/octet-stream' } });
    }
    if (path === '/api/audio') {
      let sink;
      const body = new ReadableStream({ start(c) { sink = c; audioSinks.add(c); }, cancel() { audioSinks.delete(sink); } });
      return new Response(body, { headers: { 'Content-Type': 'application/octet-stream' } });
    }
    if (path.startsWith('/art/') && ART[path.slice(5)] !== undefined) return new Response(ART[path.slice(5)]);
    return new Response('not found', { status: 404 });
  }
  if (path === '/api/import') {
    const name = (init.headers && (init.headers['X-Updater-Name'] || (init.headers.get && init.headers.get('X-Updater-Name')))) || 'updater.exe';
    if (importer.running) return json({ ok: false, error: 'an import is already running' }, 409);
    doImport(init.body, name);
    return json({ ok: true, ...state() });
  }
  if (path === '/api/mic') {   // raw s16le mono 48 kHz, as panel.py; into the DSP's mic input (needs sound on)
    const b = init.body instanceof ArrayBuffer ? init.body : ArrayBuffer.isView(init.body) ?
      init.body.buffer.slice(init.body.byteOffset, init.body.byteOffset + init.body.byteLength) : null;
    const pcm = b ? new Int16Array(b, 0, b.byteLength >> 1) : null;
    if (worker && pcm && pcm.length) worker.postMessage({ t: 'mic', pcm }, [pcm.buffer]);
    return json({ ok: true, taken: pcm ? pcm.length * 2 : 0 });
  }
  let body = {};
  try { body = JSON.parse(init.body || '{}'); } catch (e) { /* empty */ }
  try {
    if (path === '/api/start') await start(body.mode);
    else if (path === '/api/stop') await stop();
    else if (path === '/api/reset') {
      const rec = await dbGet(`${RADIO}/${body.mode}`);
      if (rec) { await stop(); rec.settings = null; await dbPut(rec); await start(body.mode); }
    } else if (path === '/api/delete') {
      if (mode === body.mode) await stop();
      await dbDel(`${RADIO}/${body.mode}`); await loadList();
    } else if (path === '/api/key') {
      if (!worker) return json(state());
      if (body.key === 'PTT') { ptt = !!body.down; worker.postMessage({ t: 'ptt', down: !!body.down }); }
      else if (body.key === 'POWER') worker.postMessage({ t: 'power', down: !!body.down });
      else worker.postMessage({ t: 'key', k: body.key, down: !!body.down });
    } else if (path === '/api/volume') { if (worker) worker.postMessage({ t: 'volume', v: Math.max(0, Math.min(255, +body.value || 0)) * 200 / 255 }); }  // panel.js 0..255 -> contract 0..200
    else if (path === '/api/encoder') { if (worker) worker.postMessage({ t: 'encoder', steps: body.steps | 0 }); }
    else return json({ ok: false, error: 'unknown ' + path }, 404);
  } catch (e) {
    error = String(e && e.message || e);
    return json({ ok: false, error, ...state() }, 400);
  }
  return json(state());
}

const realFetch = window.fetch ? window.fetch.bind(window) : null;
window.fetch = async (input, init = {}) => {
  const url = typeof input === 'string' ? input : input.url;
  if (typeof url === 'string' && /^\/(api|art)\//.test(url)) {
    const [path, query = ''] = url.split('?');
    return route((init.method || 'GET').toUpperCase(), path, query, init);
  }
  if (!realFetch) throw new TypeError('no network in this page');
  return realFetch(input, init);
};
// panel.js keeps a desktop server alive with an EventSource; nothing to keep alive here
const RealES = window.EventSource;
window.EventSource = function (url, opt) { if (/^\/api\//.test(url)) return { close() {} }; return new RealES(url, opt); };
// audio.js loads its worklet by URL: give it the inlined one
if (window.AudioWorklet && ART['@audio-worklet.js']) {
  const add = AudioWorklet.prototype.addModule;
  const blob = URL.createObjectURL(new Blob([ART['@audio-worklet.js']], { type: 'text/javascript' }));
  AudioWorklet.prototype.addModule = function (u, o) { return add.call(this, /audio-worklet\.js$/.test(u) ? blob : u, o); };
}
window.addEventListener('pagehide', () => { if (dirty) save(); });
// rx(Int16Array 48 kHz): received audio into band A (the worker opens its squelch while it plays); needs sound on
function rx(pcm) { if (worker && pcm && pcm.length) worker.postMessage({ t: 'rx', pcm }); }
window.thd7xBackend = { state, start, stop, save, rx };
loadList().catch(e => { error = 'IndexedDB: ' + e; importer.available = false; });
})();
