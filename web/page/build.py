#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the one-file offline web emulators dist/th-d74-emulator.html and dist/th-d75-emulator.html from the desktop
panel's page (emu/panel/static + emu/panel/art, used as they are), the engine worker (web/engine/dist/thd7x-worker.js:
run web/engine/build.py first), the importer (web/importer) and the page backend (web/page/backend.js).
    python3 web/page/build.py [OUTDIR]          (default: dist/ at the repository root)
Nothing from Kenwood goes in: the visitor brings the updater."""
import hashlib, json, pathlib, re, sys
ROOT = pathlib.Path(__file__).resolve().parents[2]
PANEL = ROOT / 'emu' / 'panel'
WEB = ROOT / 'web'
OUT = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'dist'
CSP = ("default-src 'none'; script-src 'unsafe-inline' 'wasm-unsafe-eval' blob:; worker-src blob:; "
       "style-src 'unsafe-inline'; img-src data: blob:; media-src blob:; connect-src 'none'; base-uri 'none'; form-action 'none'")
RADIOS = {'d74': ('TH-D74', 'V1.11', 'TH-D74_V111_e.exe'), 'd75': ('TH-D75', 'V1.03', 'TH-D75_V103_e.exe')}


def safe_js(s, what):
    if re.search(r'</script', s, re.I):
        raise SystemExit(f'{what} contains </script')
    return s


def art_map():
    """Every file the page fetches under /art/ (faces, themes), plus the audio worklet."""
    m = {}
    for p in sorted((PANEL / 'art').rglob('*')):
        if p.is_file() and p.suffix in ('.json', '.svg', '.css'):
            m[p.relative_to(PANEL / 'art').as_posix()] = p.read_text()
    m['@audio-worklet.js'] = (PANEL / 'static' / 'audio-worklet.js').read_text()
    return m


def page(radio):
    model, version, exe = RADIOS[radio]
    html = (PANEL / 'static' / 'index.html').read_text()
    css = (PANEL / 'static' / 'panel.css').read_text()
    theme_css = (PANEL / 'art' / 'theme.css').read_text()
    worker = (WEB / 'engine' / 'dist' / 'thd7x-worker.js').read_text()
    js = {n: safe_js((PANEL / 'static' / n).read_text(), n) for n in ('audio.js', 'panel.js')}
    art_js = safe_js((PANEL / 'art' / 'panel.js').read_text(), 'art/panel.js')
    imp = safe_js((WEB / 'importer' / 'thd7x_import.js').read_text(), 'importer')
    backend = safe_js((WEB / 'page' / 'backend.js').read_text(), 'backend')
    art = json.dumps(art_map()).replace('</', '<\\/')
    safe_js(worker, 'worker')

    def sub(old, new, count=1):
        nonlocal html
        if html.count(old) < 1:
            raise SystemExit(f'index.html: {old!r} not found (the panel page changed: update web/page/build.py)')
        html = html.replace(old, new, count if count else -1)

    # the page's own words first (before the scripts go in: they must not be rewritten)
    sub('accept=".exe"', 'accept=".exe,.zip"')
    sub("flash image in your data folder and boots it once (about half a minute), then starts it.",
        "flash image kept in this browser (IndexedDB), then starts it; the first start writes the radio's settings.")
    if radio == 'd75':
        html = html.replace('TH-D74_V111_e.exe', exe).replace('V1.11', version).replace('TH-D74', model)
    sub(f'<html lang="en" data-radio="d74">', f'<html lang="en" data-radio="{radio}">')
    sub('<meta charset="utf-8">', f'<meta charset="utf-8">\n<meta http-equiv="Content-Security-Policy" content="{CSP}">')
    sub('<link rel="stylesheet" href="/static/panel.css">', f'<style>\n{css}\n</style>')
    sub('<link rel="stylesheet" href="/art/theme.css">', f'<style>\n{theme_css}\n</style>')
    sub('<script src="/static/audio.js"></script>',
        f'<script>window.THD7X_ART = {art};</script>\n'
        f'<script id="thd7x-worker" type="text/plain">{worker}</script>\n'
        f'<script>\n{imp}\n</script>\n<script>\n{backend}\n</script>\n<script>\n{js["audio.js"]}\n</script>')
    sub('<script src="/static/panel.js"></script>', f'<script>\n{js["panel.js"]}\n</script>')
    sub('<script src="/art/panel.js"></script>', f'<script>\n{art_js}\n</script>')
    return html


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    for radio in RADIOS:
        h = page(radio)
        f = OUT / f'th-{radio}-emulator.html'
        f.write_text(h)
        print(f'{f.name}: {len(h) // 1024} KB, sha256 {hashlib.sha256(h.encode()).hexdigest()[:16]}')


main()
