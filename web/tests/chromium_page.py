#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Headless Chromium test of the one-file web emulator (dist/th-d7x-emulator.html, from file://) with YOUR OWN
updater (never stored in the repo):
    web/tests/chromium_page.py d74|d75 UPDATER.exe|.zip OUTDIR [--secs 20]
Imports the updater through the page's import box, waits for the radio, presses MENU, tries every theme, measures
speed, reloads the page (the image must still be there, from IndexedDB) and saves screenshots to OUTDIR."""
import argparse, json, pathlib, time
from playwright.sync_api import sync_playwright
ap = argparse.ArgumentParser()
ap.add_argument('radio', choices=['d74', 'd75']); ap.add_argument('updater'); ap.add_argument('outdir')
ap.add_argument('--secs', type=float, default=20)
a = ap.parse_args()
page_path = pathlib.Path(__file__).resolve().parents[2] / 'dist' / f'th-{a.radio}-emulator.html'
out = pathlib.Path(a.outdir); out.mkdir(parents=True, exist_ok=True)
fails = []


def check(ok, what):
    print(('ok   ' if ok else 'FAIL ') + what)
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


with sync_playwright() as p:
    b = p.chromium.launch(executable_path='/usr/bin/chromium', args=['--no-sandbox'])
    ctx = b.new_context()
    pg = ctx.new_page()
    errors = []
    pg.on('pageerror', lambda e: errors.append(str(e)))
    pg.on('console', lambda m: m.type == 'error' and errors.append(m.text))
    reqs = []
    pg.on('request', lambda r: reqs.append(r.url))
    pg.goto(page_path.as_uri())
    pg.wait_for_selector('#import:not(.hidden)', timeout=10000)
    check(True, 'import box shown on first visit')
    t0 = time.time()
    pg.set_input_files('#import-file', a.updater)
    pg.click('#import-go')
    s = wait_state(pg, lambda s: s['phase'] == 'ready' or s['importer']['error'], 120)
    check(s['phase'] == 'ready', f"imported and running after {time.time() - t0:.1f} s: {s['importer']['log'][-2:]} {s['error']}")
    pg.wait_for_timeout(a.secs * 1000)
    pg.locator('#radio').screenshot(path=str(out / 'radio.png'))
    seq0 = pg.evaluate('() => +document.querySelector("canvas").dataset.seq || 0')
    pg.evaluate('() => window.thd74.press("MENU")'); pg.wait_for_timeout(400); pg.evaluate('() => window.thd74.release("MENU")')
    pg.wait_for_timeout(2500)
    pg.locator('#radio').screenshot(path=str(out / 'menu.png'))
    seq1 = pg.evaluate('() => +document.querySelector("canvas").dataset.seq || 0')
    check(seq1 > seq0, f'MENU changed the LCD (frame {seq0} -> {seq1})')
    pg.evaluate('() => window.thd74.setVol(120)'); pg.wait_for_timeout(1500)
    e = pg.evaluate('() => window.thd7xBackend.state().error')
    check(not e, f'volume knob accepted by the engine ({e!r})')
    lcd = '() => document.querySelector("canvas").toDataURL()'
    px0 = pg.evaluate(lcd)
    pg.evaluate('() => window.thd74.post("/api/encoder", {steps: 2})'); pg.wait_for_timeout(1500)
    e = pg.evaluate('() => window.thd7xBackend.state().error')
    check(not e, f'tuning knob accepted ({e!r})')
    px1 = pg.evaluate(lcd)
    check(px1 != px0, 'tuning knob (2 detents) changed the LCD')
    pg.locator('#radio').screenshot(path=str(out / 'knob.png'))
    themes = pg.evaluate('() => [...document.querySelectorAll("#theme option")].map(o => o.value)')
    check(len(themes) >= 6, f'themes: {themes}')
    for t in themes:
        pg.select_option('#theme', t); pg.wait_for_timeout(300)
        pg.locator('#radio').screenshot(path=str(out / f'theme-{t}.png'))
    pg.select_option('#theme', themes[0])
    pg.evaluate('() => window.thd74.press("MENU")'); pg.wait_for_timeout(300); pg.evaluate('() => window.thd74.release("MENU")')
    pg.wait_for_timeout(1500)
    pg.evaluate('() => window.thd7xBackend.save()'); pg.wait_for_timeout(2000)
    pg.reload()
    s = wait_state(pg, lambda s: len(s['images']) > 0, 20)
    check(len(s['images']) > 0, f"after reload the image is still there: {s['images']}")
    # the microSD card (on by default): the blank card and what the radio wrote are kept in IndexedDB
    nchunks = pg.evaluate('''() => new Promise(ok => { const r = indexedDB.open('thd7x-emulator');
        r.onsuccess = () => { const q = r.result.transaction('images').objectStore('images').getAllKeys();
          q.onsuccess = () => ok(q.result.filter(k => String(k).includes('/card/')).length); }; })''')
    check(pg.evaluate("() => new Promise(ok => { const r = indexedDB.open('thd7x-emulator'); r.onsuccess = () => ok(r.result.version); })") == 1,
          'IndexedDB still version 1 (pages from before the card open it)')
    check(nchunks > 0, f'microSD card kept in IndexedDB ({nchunks} chunks of 64 KB)')
    nonfile = [u for u in reqs if not u.startswith(('file:', 'blob:', 'data:'))]
    check(not nonfile, f'no network requests ({nonfile[:3]})')
    check(not errors, f'no page errors ({errors[:3]})')
    b.close()
print('RESULT', 'PASS' if not fails else 'FAIL: ' + '; '.join(fails))
