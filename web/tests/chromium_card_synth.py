#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""microSD card import / export / erase of the one-file web emulator with a SYNTHETIC card (no updater, no Kenwood bytes,
no radio started): a sparse 4 GiB image with a partition table and data at a few offsets (one at the very end) goes in;
the export must give it back byte for byte; a 1 GiB image comes back padded to 4 GiB; erase leaves no chunks.
    web/tests/chromium_card_synth.py [d74|d75]"""
import pathlib, sys
from playwright.sync_api import sync_playwright
radio = sys.argv[1] if len(sys.argv) > 1 else 'd74'
page_path = pathlib.Path(__file__).resolve().parents[2] / 'dist' / f'th-{radio}-emulator.html'
fails = []


def check(ok, what):
    print(('ok   ' if ok else 'FAIL ') + what, flush=True)
    if not ok:
        fails.append(what)


JS = r'''async (size) => {
  const B = window.thd7xBackend, Z = new Blob([new Uint8Array(1 << 16)]);
  const marks = [[0, 'MBR'], [4194304, 'BOOT'], [5 << 20, 'ROOT'], [size / 2 + 12345, 'MIDDLE'], [size - 512, 'LAST']];
  const parts = [], at = [];
  let pos = 0;
  for (const [off, text] of marks) {
    while (pos + (1 << 16) <= off) { parts.push(Z); pos += 1 << 16; }
    if (off > pos) { parts.push(new Uint8Array(off - pos)); pos = off; }
    const s = new Uint8Array(512); for (let i = 0; i < text.length; i++) s[i] = text.charCodeAt(i);
    if (off === 0) { s[510] = 0x55; s[511] = 0xAA; s[450] = 0x0C; }
    parts.push(s); pos += 512; at.push(off);
  }
  while (pos + (1 << 16) <= size) { parts.push(Z); pos += 1 << 16; }
  if (pos < size) parts.push(new Uint8Array(size - pos));
  const img = new Blob(parts);
  const kept = await B.cardImport(img), n = await B.cardChunkCount(), out = await B.cardExport();
  const cmp = [];
  for (const off of at) {
    const a = new Uint8Array(await img.slice(off, off + 512).arrayBuffer()), b = new Uint8Array(await out.slice(off, off + 512).arrayBuffer());
    cmp.push(a.every((x, i) => x === b[i]));
  }
  const tail = new Uint8Array(await out.slice(size, size + 65536).arrayBuffer()).every(x => !x);
  return { inSize: img.size, outSize: out.size, kept, n, cmp, tail, st: B.state().card };
}'''

with sync_playwright() as p:
    b = p.chromium.launch(executable_path='/usr/bin/chromium', args=['--no-sandbox'])
    pg = b.new_context().new_page()
    errors, reqs = [], []
    pg.on('pageerror', lambda e: errors.append(str(e)))
    pg.on('console', lambda m: m.type == 'error' and errors.append(m.text))
    pg.on('request', lambda r: reqs.append(r.url))
    pg.goto(page_path.as_uri())
    pg.wait_for_function('() => window.thd7xBackend', timeout=10000)
    r = pg.evaluate(JS, 2 ** 32)
    check(r['inSize'] == r['outSize'] == 2 ** 32 and all(r['cmp']), f"4 GiB synthetic card back byte for byte at every mark ({r['cmp']})")
    check(r['kept'] == r['n'] == 5, f"only the 5 chunks with data stored (kept {r['kept']}, stored {r['n']})")
    r = pg.evaluate(JS, 2 ** 30)
    check(r['inSize'] == 2 ** 30 and r['outSize'] == 2 ** 32 and all(r['cmp']) and r['tail'],
          f"1 GiB card imported, exported as 4 GiB with the same data and zeros after ({r['cmp']}, {r['st']['done']})")
    check(r['n'] == 5, f"the 4 GiB card's chunks are gone (stored {r['n']})")
    pg.evaluate('() => window.thd7xBackend.cardErase()')
    check(pg.evaluate('() => window.thd7xBackend.cardChunkCount()') == 0, 'erase leaves no chunks')
    e = pg.evaluate('() => window.thd7xBackend.cardExport().then(() => "", e => e.message)')
    check('no microSD card yet' in e, f'export of no card refused ({e[:50]}...)')
    check(pg.evaluate("() => new Promise(ok => { const r = indexedDB.open('thd7x-emulator'); r.onsuccess = () => ok(r.result.version); })") == 1,
          'IndexedDB still version 1')
    nonfile = [u for u in reqs if not u.startswith(('file:', 'blob:', 'data:'))]
    check(not nonfile, f'no network requests ({nonfile[:3]})')
    check(not errors, f'no page errors ({errors[:3]})')
    b.close()
print('RESULT', 'PASS' if not fails else 'FAIL: ' + '; '.join(fails))
