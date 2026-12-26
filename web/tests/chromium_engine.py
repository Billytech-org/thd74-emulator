#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Headless Chromium test of web/engine/dist/thd7x-test.html with YOUR flash image (never stored in the repo).
    web/tests/chromium_engine.py FLASH.bin OUTDIR [--secs 20]
Loads the page from file://, picks the image, waits for the main screen, measures speed at real-time pacing and
flat out, presses MENU, saves LCD screenshots to OUTDIR."""
import argparse, json, pathlib, time
from playwright.sync_api import sync_playwright
ap = argparse.ArgumentParser()
ap.add_argument('flash'); ap.add_argument('outdir'); ap.add_argument('--secs', type=float, default=20)
a = ap.parse_args()
page_path = pathlib.Path(__file__).resolve().parents[1] / 'engine' / 'dist' / 'thd7x-test.html'
out = pathlib.Path(a.outdir); out.mkdir(parents=True, exist_ok=True)
with sync_playwright() as p:
    b = p.chromium.launch(executable_path='/usr/bin/chromium', args=['--no-sandbox'])
    pg = b.new_page()
    pg.on('console', lambda m: print('console:', m.text))
    pg.goto(page_path.as_uri())
    t0 = time.time()
    pg.set_input_files('#file', a.flash)
    for _ in range(1200):                      # poll: the page's CSP forbids the string eval wait_for_function uses
        if any(d['t'] in ('ready', 'error') for d in pg.evaluate('() => window.engineLog')):
            break
        time.sleep(0.1)
    print('ready after %.1f s wall' % (time.time() - t0), json.dumps([d for d in pg.evaluate('() => window.engineLog')]))
    pg.wait_for_timeout(a.secs * 1000)
    s = pg.evaluate('() => window.engineStat')
    print('real-time pacing: after %.1f s wall: %s' % (time.time() - t0, json.dumps(s)))
    pg.locator('#lcd').screenshot(path=str(out / 'main.png'))
    print('audio before MENU:', pg.evaluate('() => window.engineAudio'))
    pg.click('text=MENU'); pg.wait_for_timeout(3000)
    print('audio after MENU:', pg.evaluate('() => window.engineAudio'))
    pg.locator('#lcd').screenshot(path=str(out / 'menu.png'))
    pg.click('#max'); pg.wait_for_timeout(8000)
    s2 = pg.evaluate('() => window.engineStat')
    print('max speed: %s' % json.dumps(s2))
    print('log', json.dumps(pg.evaluate('() => window.engineLog')))
    b.close()
