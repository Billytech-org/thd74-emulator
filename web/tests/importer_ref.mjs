// SPDX-License-Identifier: GPL-2.0-or-later
// Prints the TH-D75 reference hashes for web/importer/thd7x_import.js from YOUR OWN stock updater: node importer_ref.mjs TH-D75_V103_e.exe
import { createRequire } from 'module'; import fs from 'fs';
const require = createRequire(import.meta.url);
const I = require(new URL('../importer/thd7x_import.js', import.meta.url).pathname);
const r = await I.importUpdater(new Uint8Array(fs.readFileSync(process.argv[2])));
const M = I.MODELS['TH-D75'], X = I._internal, segs = X.segmentsOf(M, r.image);
const seg = {}; // keys print in numeric order (FONT 0x61500000 before VOICE 0x61600000)
for (const sa of [0x60200000, 0x60600000, 0x60E00000, 0x61600000, 0x61500000]) seg[sa] = await X.sha256(segs[sa]);
const out = { seg, banner: await X.sha256(segs[0x60200040]), fwHeader: await X.sha256(segs[0x60200000].subarray(0, 0x100)), assembled: await X.sha256(r.image) };
console.log(JSON.stringify(out, null, 1));
