// SPDX-License-Identifier: GPL-2.0-or-later
// Run the WASI build of thd7x-lite under Node:
//   node web/tests/node_wasi_run.mjs WASM DIR -- ARGS...   (DIR is visible to the program as /d)
import { WASI } from 'node:wasi';
import { readFileSync } from 'node:fs';
const [wasm, dir, sep, ...args] = process.argv.slice(2);
if (!wasm || !dir || sep !== '--') { console.error('usage: node_wasi_run.mjs WASM DIR -- ARGS...'); process.exit(2); }
const wasi = new WASI({ version: 'preview1', args: ['thd7x-lite', ...args], preopens: { '/d': dir }, returnOnExit: true });
const { instance } = await WebAssembly.instantiate(readFileSync(wasm), wasi.getImportObject());
const t0 = performance.now();
const rc = wasi.start(instance);
console.error(`exit ${rc}, wall ${((performance.now() - t0) / 1000).toFixed(2)} s`);
process.exit(rc);
