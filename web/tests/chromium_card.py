#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Headless Chromium test of the microSD card export / import / erase of the one-file web emulator, with YOUR OWN
updater (never stored in the repo):
    web/tests/chromium_card.py d74|d75 UPDATER.exe|.zip OUTDIR [--secs 25]
Imports the updater, lets the radio run (it makes its folder on the blank card), exports the card (must be a 4 GiB raw
image equal to the stored chunks), erases it, imports the exported image back (the same chunks must come back), starts
the radio on it, and checks the refusals (not a card image, too big, not whole sectors). No network, no page errors."""
import argparse, pathlib, time
from playwright.sync_api import sync_playwright
ap = argparse.ArgumentParser()
ap.add_argument('radio', choices=['d74', 'd75']); ap.add_argument('updater'); ap.add_argument('outdir')
ap.add_argument('--secs', type=float, default=25)
a = ap.parse_args()
page_path = pathlib.Path(__file__).resolve().parents[2] / 'dist' / f'th-{a.radio}-emulator.html'
out = pathlib.Path(a.outdir); out.mkdir(parents=True, exist_ok=True)
fails = []


def check(ok, what):
    print(('ok   ' if ok else 'FAIL ') + what, flush=True)
    if not ok:
        fails.append(what)


def wait_state(pg, pred, secs):
    t0 = time.time()
    while time.time() - t0 < secs:
        s = pg.evaluate('() => window.thd7xBackend && window.thd7xBackend.state()')
        if s and pred(s):
            return s
        time.sleep(0.25)
    return pg.evaluate('() => window.thd7xBackend && window.thd7xBackend.state()')


def fat32_root(img):
    """Names in the root directory of the card's first FAT32 partition (one cluster is enough here)."""
    import struct
    lba = struct.unpack_from('<I', img, 454)[0] * 512
    bps, spc, rsvd, nf = struct.unpack_from('<HBHB', img, lba + 11)
    fatsz, root = struct.unpack_from('<I', img, lba + 36)[0], struct.unpack_from('<I', img, lba + 44)[0]
    at = lba + (rsvd + nf * fatsz + (root - 2) * spc) * bps
    names = []
    for o in range(at, at + spc * bps, 32):
        e = img[o:o + 32]
        if e[0] == 0:
            break
        if e[0] != 0xE5 and e[11] != 0x0F and not e[11] & 0x08:
            names.append(e[:8].decode('latin1').strip() + ('/' if e[11] & 0x10 else ''))
    return names


# digest of the stored card: index list + a cheap checksum per chunk
DIGEST = '''() => new Promise(ok => { const r = indexedDB.open('thd7x-emulator');
  r.onsuccess = () => { const q = r.result.transaction('images').objectStore('images').getAll(IDBKeyRange.bound('RADIO/card/', 'RADIO/card/\\uffff'));
    q.onsuccess = () => ok(q.result.map(x => { const w = new Uint32Array(x.data); let h = 0;
      for (let i = 0; i < w.length; i++) h = (Math.imul(h, 31) + w[i]) >>> 0;
      return [+x.id.split('/')[2], x.data.byteLength, h]; }).sort((p, q) => p[0] - q[0])); }; })'''.replace('RADIO', a.radio)

with sync_playwright() as p:
    b = p.chromium.launch(executable_path='/usr/bin/chromium', args=['--no-sandbox'])
    pg = b.new_context().new_page()
    errors, reqs = [], []
    pg.on('pageerror', lambda e: errors.append(str(e)))
    pg.on('console', lambda m: m.type == 'error' and errors.append(m.text))
    pg.on('request', lambda r: reqs.append(r.url))
    pg.goto(page_path.as_uri())
    pg.wait_for_selector('#import:not(.hidden)', timeout=10000)
    e = pg.evaluate('() => window.thd7xBackend.cardExport().then(() => "", e => e.message)')
    check('no microSD card yet' in e, f'export before any card refused: {e!r}')
    pg.set_input_files('#import-file', a.updater)
    pg.click('#import-go')
    s = wait_state(pg, lambda s: s['phase'] == 'ready' or s['importer']['error'], 120)
    check(s['phase'] == 'ready', f"radio running: {s['error']}")
    pg.wait_for_timeout(a.secs * 1000)
    t0 = time.time()
    r = pg.evaluate('''async () => { const B = window.thd7xBackend, blob = await B.cardExport();
        const head = new Uint8Array(await blob.slice(0, 512).arrayBuffer()), mid = new Uint8Array(await blob.slice(2 ** 31, 2 ** 31 + 65536).arrayBuffer());
        window._card = blob;
        return { size: blob.size, sig: head[510] * 256 + head[511], type: head[450], midZero: mid.every(x => !x) }; }''')
    check(r['size'] == 2 ** 32 and r['sig'] == 0x55AA and r['type'] == 0x0C and r['midZero'],
          f'export: 4 GiB raw image, MBR 55AA, FAT32 partition, empty middle ({r}, {time.time() - t0:.1f} s)')
    import base64   # the first 6 MiB (MBR, FATs, root directory) as base64: a plain array of numbers is too much for the driver
    head = base64.b64decode(pg.evaluate('''async () => { const u = new Uint8Array(await window._card.slice(0, 6 << 20).arrayBuffer());
        let s = ''; for (let i = 0; i < u.length; i += 32768) s += String.fromCharCode.apply(null, u.subarray(i, i + 32768)); return btoa(s); }'''))
    (out / 'card-head.img').write_bytes(head)
    names = fat32_root(head)
    check(len(names) > 0, f'exported card: FAT32 root directory holds {names}')
    s = pg.evaluate('() => window.thd7xBackend.state()')
    check(s['phase'] == 'ready', 'radio still running after the export (it only saved)')
    d0 = pg.evaluate(DIGEST)
    check(len(d0) > 0 and all(x[1] == 65536 for x in d0), f'stored card: {len(d0)} chunks of 64 KB')
    # the exported image read back equals the stored chunks
    same = pg.evaluate('''async (d) => { const blob = window._card; for (const [i, n, h] of d) {
        const w = new Uint32Array(await blob.slice(i * 65536, (i + 1) * 65536).arrayBuffer()); let x = 0;
        for (let k = 0; k < w.length; k++) x = (Math.imul(x, 31) + w[k]) >>> 0; if (x !== h) return i; } return -1; }''', d0)
    check(same == -1, f'export holds exactly the stored chunks (first differing chunk {same})')
    pg.evaluate('() => window.thd7xBackend.cardErase()')
    pg.wait_for_timeout(1500)
    n = pg.evaluate('() => window.thd7xBackend.cardChunkCount()')
    # the restarted radio has a new blank card in the worker; nothing stored until it saves
    check(pg.evaluate('() => window.thd7xBackend.state().card.done') == 'card erased', f'erase ({n} chunks stored right after)')
    t0 = time.time()
    kept = pg.evaluate('() => window.thd7xBackend.cardImport(window._card)')
    dt = time.time() - t0
    d1 = pg.evaluate(DIGEST)
    check(d1 == d0, f'import of the exported image: same {kept} chunks back ({dt:.1f} s for 4 GiB)')
    s = wait_state(pg, lambda s: s['phase'] == 'ready', 90)
    check(s['phase'] == 'ready' and not s['error'], f"radio restarted on the imported card ({s['error']!r}; {s['card']['done']})")
    pg.wait_for_timeout(8000)
    pg.locator('#radio').screenshot(path=str(out / 'after-import.png'))
    for what, js in [('no 55 AA', 'new Blob([new Uint8Array(1 << 20)])'),
                     ('4 GiB', 'new Blob(Array(80).fill(new Blob([new Uint8Array(1 << 26)])))'),
                     ('sectors', 'new Blob([new Uint8Array(1000)])')]:
        e = pg.evaluate(f'() => window.thd7xBackend.cardImport({js}).then(() => "", e => e.message)')
        check(what in e, f'refused ({what}): {e!r}')
    d2 = pg.evaluate(DIGEST)
    check(d2[:len(d0)] == d0[:len(d2)] and len(d2) >= len(d0) - 0, f'refusals left the card alone ({len(d2)} chunks)')
    nonfile = [u for u in reqs if not u.startswith(('file:', 'blob:', 'data:'))]
    check(not nonfile, f'no network requests ({nonfile[:3]})')
    check(not errors, f'no page errors ({errors[:3]})')
    b.close()
print('RESULT', 'PASS' if not fails else 'FAIL: ' + '; '.join(fails))
