#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Headless Chromium: the one-file web emulator with sound (?sound=1: the DSP simulator on) and YOUR OWN updater
(never stored in the repo):
    web/tests/chromium_sound.py d74|d75 UPDATER.exe|.zip OUTDIR [--secs 40]
Imports, starts, then measures over --secs of wall time: the radio's own speed (virtual seconds per wall second,
must stay near 1.0: the UI keeps real time), the sound's sample rate (48000/s = sound at real time) and the DSP's
share of guest time the worker settled on; MENU must still work. Writes OUTDIR/sound.json."""
import argparse, json, pathlib, time
from playwright.sync_api import sync_playwright

ap = argparse.ArgumentParser()
ap.add_argument('radio', choices=['d74', 'd75']); ap.add_argument('updater'); ap.add_argument('outdir')
ap.add_argument('--secs', type=float, default=40)
a = ap.parse_args()
page = pathlib.Path(__file__).resolve().parents[2] / 'dist' / f'th-{a.radio}-emulator.html'
out = pathlib.Path(a.outdir); out.mkdir(parents=True, exist_ok=True)
fails = []
def check(ok, what):
    print(('ok   ' if ok else 'FAIL ') + what, flush=True)
    if not ok: fails.append(what)
st = lambda pg: pg.evaluate('() => window.thd7xBackend.state()')

with sync_playwright() as p:
    b = p.chromium.launch(executable_path='/usr/bin/chromium', args=['--no-sandbox', '--autoplay-policy=no-user-gesture-required'])
    pg = b.new_context().new_page()
    errors = []
    pg.on('pageerror', lambda e: errors.append(str(e)))
    pg.goto(page.as_uri() + '?sound=1')
    pg.wait_for_selector('#import:not(.hidden)', timeout=10000)
    pg.set_input_files('#import-file', a.updater); pg.click('#import-go')
    t0 = time.time()
    while time.time() - t0 < 180:
        s = st(pg)
        if s['phase'] == 'ready' or s['importer']['error']: break
        pg.wait_for_timeout(500)
    check(s['phase'] == 'ready', f"running with sound after {time.time() - t0:.1f} s {s['error']}")
    check(s['audio'].get('sound') is True, 'state says sound on')
    # let the first boot (D74) and the share settle, then measure
    pg.wait_for_timeout(15000)
    samples = []
    w0, e0 = time.time(), st(pg)['engine']
    for _ in range(int(a.secs // 5)):
        pg.wait_for_timeout(5000)
        e = st(pg)['engine']; samples.append({'t': round(time.time() - w0, 1), **e})
        print('  ', samples[-1], flush=True)
    w1, e1 = time.time(), st(pg)['engine']
    rt = (e1['vtime'] - e0['vtime']) / (w1 - w0)
    rate = sum(x['audioRate'] for x in samples[-3:]) / 3
    share = sum(x['dspShare'] for x in samples[-3:]) / 3
    check(rt > 0.9, f'radio keeps real time with the DSP on: {rt:.3f} virtual s per wall s')
    check(rate > 1000, f'sound: {rate:.0f} samples/s = {rate / 48000:.2f}x real time, DSP share {share / 10:.0f} %')
    seq0 = pg.evaluate('() => +document.querySelector("canvas").dataset.seq || 0')
    pg.evaluate('() => window.thd74.press("MENU")'); pg.wait_for_timeout(400); pg.evaluate('() => window.thd74.release("MENU")')
    pg.wait_for_timeout(2500)
    seq1 = pg.evaluate('() => +document.querySelector("canvas").dataset.seq || 0')
    check(seq1 > seq0, f'MENU changed the LCD with sound on (frame {seq0} -> {seq1})')
    # received audio: a 1 kHz tone into band A (rx opens its squelch) must reach the speaker; silence before
    pg.evaluate('() => { window.thd74.press("MENU"); setTimeout(() => window.thd74.release("MENU"), 300); }')   # back to the main screen
    pg.wait_for_timeout(3000)
    lv0 = st(pg)['audio'].get('level', -1)
    tone = '''() => { const n = 48000; const p = new Int16Array(n);
      for (let i = 0; i < n; i++) p[i] = Math.round(8000 * Math.sin(2 * Math.PI * 1000 * i / 48000));
      window.thd7xBackend.rx(p); }'''
    lv1 = 0
    for _ in range(6):                      # 6 s of tone, 1 s at a time (the engine keeps at most 2 s queued)
        pg.evaluate(tone); pg.wait_for_timeout(1000)
        lv1 = max(lv1, st(pg)['audio'].get('level', -1))
    pg.wait_for_timeout(6000)
    lv2 = st(pg)['audio'].get('level', -1)
    check(lv0 < 300 and lv1 > 1000, f'rx tone reaches the speaker (speaker RMS before {lv0}, with the tone {lv1})')
    check(lv2 < 300, f'squelch closes after the rx audio (speaker RMS {lv2})')
    status = pg.evaluate('() => (document.getElementById("status") || {}).textContent || ""')
    print('   status line:', status)
    pg.locator('#radio').screenshot(path=str(out / 'sound.png'))
    check(not errors, f'no page errors ({errors[:3]})')
    json.dump({'realtime': rt, 'rate': rate, 'share': share, 'samples': samples, 'status': status}, open(out / 'sound.json', 'w'), indent=1)
    b.close()
print('RESULT', 'PASS' if not fails else 'FAIL')
