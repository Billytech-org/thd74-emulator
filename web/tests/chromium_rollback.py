#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Rollback check of the TH-D74 web page's storage: the NEW page imports YOUR OWN updater and runs (writing its settings and
microSD card to IndexedDB), then the OLD page (an earlier build) opens the same browser profile: it must list and start the
image, and the new page must still find its card afterwards.
    web/tests/chromium_rollback.py NEW.html OLD.html UPDATER.exe WORKDIR"""
import sys, time, shutil, pathlib
from playwright.sync_api import sync_playwright
new, old, upd, d = sys.argv[1:5]
d = pathlib.Path(d); d.mkdir(parents=True, exist_ok=True)
shutil.copy(new, d / 'new.html'); shutil.copy(old, d / 'old.html')    # same folder: same file:// storage
prof = d / 'profile'; shutil.rmtree(prof, ignore_errors=True)
def st(pg): return pg.evaluate('() => window.thd7xBackend && window.thd7xBackend.state()')
def wait(pg, pred, secs):
    t0 = time.time()
    while time.time() - t0 < secs:
        s = st(pg)
        if s and pred(s): return s
        pg.wait_for_timeout(500)
    return st(pg)
with sync_playwright() as p:
    ctx = p.chromium.launch_persistent_context(str(prof), executable_path='/usr/bin/chromium', args=['--no-sandbox'])
    pg = ctx.new_page(); errs = []
    pg.on('pageerror', lambda e: errs.append(str(e)))
    pg.goto((d / 'new.html').as_uri()); pg.wait_for_selector('#import:not(.hidden)', timeout=10000)
    pg.set_input_files('#import-file', upd); pg.click('#import-go')
    s = wait(pg, lambda s: s['phase'] == 'ready', 120); print('new page running:', s['phase'])
    pg.wait_for_timeout(25000)
    pg.evaluate('() => window.thd7xBackend.save()'); pg.wait_for_timeout(3000)
    pg.goto((d / 'old.html').as_uri())
    s = wait(pg, lambda s: len(s['images']) > 0, 20)
    print('old page: images', [i['name'] for i in s['images']], 'error', repr(s['error']), 'page errors', errs[:2])
    ok_old = len(s['images']) == 1 and not s['error'] and not errs
    pg.evaluate('() => window.thd74.post("/api/start", {mode: "stock"})')
    s = wait(pg, lambda s: s['phase'] == 'ready', 60); print('old page starts the image:', s['phase'], repr(s['error']))
    ok_old = ok_old and s['phase'] == 'ready'
    pg.goto((d / 'new.html').as_uri())
    s = wait(pg, lambda s: len(s['images']) > 0, 20)
    n = pg.evaluate("""() => new Promise(ok => { const r = indexedDB.open('thd7x-emulator'); r.onsuccess = () => {
        const q = r.result.transaction('images').objectStore('images').getAllKeys(); q.onsuccess = () => ok(q.result.filter(k => String(k).includes('/card/')).length); }; })""")
    print('back on the new page: images', [i['name'] for i in s['images']], 'card chunks', n)
    print('PASS' if ok_old and n > 0 and len(s['images']) == 1 else 'FAIL')
    ctx.close()
