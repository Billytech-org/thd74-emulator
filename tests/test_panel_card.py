# SPDX-License-Identifier: GPL-2.0-or-later
"""The desktop panel's microSD card routes (GET /api/card, POST /api/card/import, POST /api/card/erase) with a synthetic
card and no radio running (no QEMU, no Kenwood bytes): python3 -m pytest -q tests/test_panel_card.py"""
import http.client, json, os, socket, subprocess, sys, time
from pathlib import Path
import pytest

ROOT = Path(__file__).resolve().parents[1]
PANEL = ROOT / 'emu' / 'panel' / 'panel.py'


def free_port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p


@pytest.fixture
def panel(tmp_path):
    port = free_port()
    env = dict(os.environ, THD74_DATA=str(tmp_path / 'data'))
    p = subprocess.Popen([sys.executable, str(PANEL), '--port', str(port), '--run', str(tmp_path / 'run'),
                          '--qemu', '/bin/false', '--no-import', '--image', f'none={tmp_path}/none.bin'],
                         env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    for _ in range(100):
        try:
            socket.create_connection(('127.0.0.1', port), 0.2).close(); break
        except OSError:
            time.sleep(0.1)
    yield port, tmp_path / 'run' / 'card.img'
    p.terminate(); p.wait(5)


def req(port, method, path, body=None, headers=None, stream=None, length=None):
    c = http.client.HTTPConnection('127.0.0.1', port, timeout=120)
    h = dict(headers or {})
    if stream is not None:
        h['Content-Length'] = str(length)
        c.putrequest(method, path)
        for k, v in h.items():
            c.putheader(k, v)
        c.endheaders()
        for b in stream:
            c.send(b)
    else:
        c.request(method, path, body=body, headers=h)
    r = c.getresponse()
    return r.status, r


def image(size, marks):
    """A synthetic card of `size` bytes as 1 MiB pieces: zeros, a 55 AA first sector, text at the marks."""
    for off in range(0, size, 1 << 20):
        b = bytearray(min(1 << 20, size - off))
        for at, text in marks:
            if off <= at < off + len(b):
                b[at - off:at - off + len(text)] = text
        if off == 0:
            b[510:512] = b'\x55\xaa'
        yield bytes(b)


def test_card_routes(panel):
    port, card = panel
    st, r = req(port, 'GET', '/api/card')
    assert st == 404 and 'no microSD card' in json.loads(r.read())['error']
    marks = [(0, b'MBR'), (5 << 20, b'ROOT'), ((1 << 30) - 512, b'LAST')]
    st, r = req(port, 'POST', '/api/card/import', headers={'X-Card-Image': '1'}, stream=image(1 << 30, marks), length=1 << 30)
    assert st == 200 and json.loads(r.read())['ok']
    assert card.stat().st_size == 4 << 30
    assert os.stat(card).st_blocks * 512 < 64 << 20            # written sparse
    st, r = req(port, 'GET', '/api/card')
    assert st == 200 and int(r.getheader('Content-Length')) == 4 << 30 and 'microsd.img' in r.getheader('Content-Disposition')
    got, off = {}, 0
    while True:
        b = r.read(1 << 20)
        if not b:
            break
        for at, text in marks:
            if off <= at < off + len(b):
                got[at] = b[at - off:at - off + len(text)]
        off += len(b)
    assert off == 4 << 30 and got == dict(marks)
    st, r = req(port, 'POST', '/api/card/erase', body=b'{}', headers={'Content-Type': 'application/json'})
    assert st == 200
    with open(card, 'rb') as f:
        head = f.read((5 << 20) + 16)
    assert head[510:512] == b'\x55\xaa' and b'ROOT' not in head and card.stat().st_size == 4 << 30


@pytest.mark.parametrize('size,first,what', [(1000, None, 'sectors'), (1 << 20, b'\0' * 512, '55 AA'), ((5 << 30), None, '4 GiB')])
def test_card_refusals(panel, size, first, what):
    port, card = panel
    if first is None:
        st, r = req(port, 'POST', '/api/card/import', headers={'X-Card-Image': '1', 'Content-Length': str(size)}, body=b'')
    else:
        st, r = req(port, 'POST', '/api/card/import', headers={'X-Card-Image': '1'}, stream=iter([first + bytes(size - 512)]), length=size)
    assert st == 400 and what in json.loads(r.read())['error']
    assert not card.exists()


def test_card_needs_header(panel):
    port, card = panel
    st, r = req(port, 'POST', '/api/card/import', stream=image(1 << 20, []), length=1 << 20)
    assert st == 400 and not card.exists()
