#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The installed Windows emulator, checked under wine on Linux (no Windows machine needed):
    WINEPREFIX=DIR wine TH-D74-Emulator-Setup-VERSION.exe /S
    WINEPREFIX=DIR python3 installer/windows/wine_check.py d74|d75 YOUR_UPDATER.exe|.zip PORT OUTDIR
Starts the installed launcher (its embeddable Python) without a browser, imports your own updater through the
panel API (as the import page does), waits for the first boot, starts the image, checks the LCD frame, MENU and
PTT, stops. Writes OUTDIR/result.json and PNGs of the LCD (keep OUTDIR out of the repository: it shows the radio).
Wine 8: the embeddable Python stops at start ("init_sys_streams ... Invalid handle") when its stdout is a regular
file or its stdin is /dev/null, so the launcher gets pipes."""
import getpass, hashlib, json, os, subprocess, sys, time, urllib.request, zlib, struct
from pathlib import Path
radio, upd, port, out = sys.argv[1], Path(sys.argv[2]), int(sys.argv[3]), Path(sys.argv[4])
out.mkdir(parents=True, exist_ok=True)
INST = 'C:\\users\\' + getpass.getuser() + '\\AppData\\Local\\Programs\\TH-D74 Emulator'
if 'WINEPREFIX' not in os.environ:
    sys.exit('set WINEPREFIX to the prefix the installer was installed into')
env = dict(os.environ, WINEDEBUG='-all')
B = f'http://127.0.0.1:{port}'
res = []
def check(n, ok, d=''):
    res.append((n, bool(ok), str(d))); print(('PASS ' if ok else 'FAIL ') + n + '  ' + str(d), flush=True)
def get(p, t=10):
    with urllib.request.urlopen(B + p, timeout=t) as r: return r.status, r.read()
def post(p, obj=None, raw=None, headers=None):
    h = {'Content-Type': 'application/json'} if raw is None else {'Content-Type': 'application/octet-stream'}
    h.update(headers or {})
    req = urllib.request.Request(B + p, data=raw if raw is not None else json.dumps(obj or {}).encode(), headers=h, method='POST')
    try:
        with urllib.request.urlopen(req, timeout=60) as r: return json.loads(r.read() or b'{}')
    except urllib.error.HTTPError as e: return json.loads(e.read() or b'{}')
def state(): return json.loads(get('/api/state')[1])
def png(path, rgb, w=240, h=180):
    raw = b''.join(b'\0' + rgb[y*w*3:(y+1)*w*3] for y in range(h))
    c = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    Path(path).write_bytes(b'\x89PNG\r\n\x1a\n' + c(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + c(b'IDAT', zlib.compress(raw)) + c(b'IEND', b''))
t0 = time.time()
p = subprocess.Popen(['wine', INST + '\\python\\python.exe', INST + '\\emu\\panel\\windows\\launch.py', '--radio', radio,
                      '--no-browser', '--port', str(port), '--idle-exit', '0'],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
import threading
logf = open(out / 'launch.out', 'wb')
threading.Thread(target=lambda: [logf.write(l) or logf.flush() for l in p.stdout], daemon=True).start()
try:
    s = None
    while time.time() - t0 < 120:
        try: s = state(); break
        except OSError: time.sleep(1)
    check('launcher starts the panel', s is not None, f'{time.time()-t0:.1f} s, radio {s and s.get("radio")}')
    if not s: sys.exit(1)
    t1 = time.time()
    r = post('/api/import', raw=upd.read_bytes(), headers={'X-Updater-Name': upd.name, 'Origin': B})
    check('import accepted', r.get('ok'), r.get('error', ''))
    while time.time() - t1 < 600:
        im = state()['importer']
        if not im['running']: break
        time.sleep(3)
    check('import decoded + first boot', im['result'] and not im['error'], f"{time.time()-t1:.0f} s; {im['result']}; {im['error']}")
    (out / 'import.log').write_text(json.dumps(im.get('log'), indent=1))
    s = state()
    names = [i['name'] for i in s['images']]
    check('image listed', names, s['images'])
    want = (im.get('result') or {}).get('name') or names[0]          # the image just imported
    if s['phase'] == 'off' or s.get('mode') != want: post('/api/start', {'mode': want})
    t2 = time.time()
    while time.time() - t2 < 240:
        s = state()
        if s['phase'] == 'ready': break
        time.sleep(1)
    check('boot to main screen', s['phase'] == 'ready', f"boot_secs {s.get('boot_secs')}, waited {time.time()-t2:.0f} s")
    time.sleep(3)
    st, rgb = get('/api/frame?since=-1')
    check('frame 240x180', st == 200 and len(rgb) == 240*180*3, len(rgb)); png(out / 'main.png', rgb)
    h0 = hashlib.sha1(rgb).hexdigest()
    post('/api/key', {'key': 'MENU', 'down': True}); time.sleep(0.25); post('/api/key', {'key': 'MENU', 'down': False}); time.sleep(3)
    _, rgb2 = get('/api/frame?since=-1'); png(out / 'menu.png', rgb2)
    check('MENU changes the LCD', hashlib.sha1(rgb2).hexdigest() != h0)
    post('/api/encoder', {'steps': 2}); time.sleep(2)
    _, rgb3 = get('/api/frame?since=-1'); png(out / 'knob.png', rgb3)
    check('tuning knob (2 detents) changes the LCD', hashlib.sha1(rgb3).hexdigest() != hashlib.sha1(rgb2).hexdigest())
    post('/api/key', {'key': 'MENU', 'down': True}); time.sleep(0.25); post('/api/key', {'key': 'MENU', 'down': False}); time.sleep(2)
    post('/api/key', {'key': 'PTT', 'down': True}); time.sleep(1.5); ptt = state()['ptt']
    post('/api/key', {'key': 'PTT', 'down': False}); time.sleep(1.5)
    check('PTT held -> ptt, released -> off', ptt and not state()['ptt'])
    _, rgb3 = get('/api/frame?since=-1'); png(out / 'after.png', rgb3)
    post('/api/stop', {})
finally:
    time.sleep(2)
    p.terminate()
    try: p.wait(15)
    except subprocess.TimeoutExpired: p.kill()
json.dump(res, open(out / 'result.json', 'w'), indent=1)
print('ALL PASSED' if all(r[1] for r in res) else 'SOME FAILED')
