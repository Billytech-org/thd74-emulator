#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Headless-Chromium test of the front panel's import page: progress steps, errors, selection, delete.

    emu/panel/import_test.py                                  mock: synthetic updaters, a stand-in QEMU
    emu/panel/import_test.py --qemu QEMU --updater A.exe [--updater B.exe ...] [--expect frank,stock]
                                                              real: your own updaters, in that order

Starts its own panel.py on a temporary data folder (THD74_DATA is never used; the folder is deleted at the
end, so nothing made from a real updater is kept) and drives the page in Chromium (Playwright):
  * the import page opens by itself when there is no image;
  * an invalid file is refused with a plain message, and the Import button comes back;
  * each updater: while it imports, the Import button is off, the step list moves through 'Checking the
    file', 'Decoding the firmware' (with a percentage), 'Building the emulator image', 'First boot' (seconds
    and a countdown) and the bar grows; no gap of more than 3 s without a change on the page; then the page
    says Ready, closes the import page, and the new image is the selected one and running;
  * the image list holds every imported image (stock first), and Delete removes the selected one;
  * no request leaves 127.0.0.1.
The stand-in QEMU (mock) writes a settings store in the first boot and answers the monitor for the radio, so
the flow runs without firmware; its synthetic updaters are not stock V1.11, so they import as "modified".
Needs: playwright (Python) and a Chromium. Exit 0 = all passed.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FAILS = []

FAKE_QEMU = r'''#!/usr/bin/env python3
# stand-in for qemu-system-arm -M thd74 (emu/panel/import_test.py): first boot = writes a settings store;
# radio = answers the HMP monitor on its unix socket and screendumps a grey LCD
import os, socket, sys, time
argv = sys.argv
f = [a.split("file=", 1)[1] for a in argv if a.startswith("if=pflash")][0]
mon = argv[argv.index("-monitor") + 1]
if mon == "stdio":
    b = bytearray(open(f, "rb").read())
    b[0xA0000:0xA0002] = bytes([0x80, 0x3F]); b[0xA0008:0xA000A] = bytes([0x3F, 0x00]); b[0xA0400] = 4
    open(f, "r+b").write(b)
    for line in sys.stdin:
        if line.strip() == "quit":
            break
    sys.exit(0)
path = mon.split("unix:", 1)[1].split(",", 1)[0]
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(path); s.listen(4)
while True:
    c, _ = s.accept()
    c.sendall(b"QEMU stand-in monitor\r\n(qemu) ")
    buf = b""
    while True:
        d = c.recv(4096)
        if not d:
            break
        buf += d
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            cmd = line.decode().strip()
            if cmd == "quit":
                c.close(); sys.exit(0)
            if cmd.startswith("screendump "):
                open(cmd.split()[1], "wb").write(b"P6 240 180 255\n" + bytes([90]) * (240 * 180 * 3))
            c.sendall(line + b"\r\n(qemu) ")
'''


def check(name, ok, detail=""):
    print(f"{'PASS' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""), flush=True)
    if not ok:
        FAILS.append(name)


def state(port):
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/state", timeout=5) as r:
        return json.loads(r.read())


def watch_import(page, port, timeout, shot=None):
    """Follow one import on the page until the import page closes; returns what was seen. shot(): called
    once, a few seconds into the first boot."""
    seen = {"steps": [], "notes": set(), "max_gap": 0.0, "bars": [], "button_off": True, "kind": ""}
    boot_at = 0
    last_sig, last_change, t0 = None, time.time(), time.time()
    while time.time() - t0 < timeout:
        snap = page.evaluate("""() => {
            const a = document.querySelector('#import-steps li.active');
            return { active: a ? a.dataset.step : null, text: a ? a.textContent : '',
                     bar: document.getElementById('import-bar').style.width,
                     go: document.getElementById('import-go').disabled,
                     shown: !document.getElementById('import').classList.contains('hidden'),
                     kind: document.getElementById('import-kind').textContent,
                     note: document.getElementById('import-note').textContent,
                     err: document.getElementById('import-error').textContent }; }""")
        if snap["active"] and (not seen["steps"] or seen["steps"][-1] != snap["active"]):
            seen["steps"].append(snap["active"])
            if snap["active"] == "boot":
                boot_at = time.time()
        if shot and snap["active"] == "boot" and time.time() - boot_at > 4:
            shot()
            shot = None
        if snap["active"]:
            seen["button_off"] &= snap["go"]
            seen["notes"].add(snap["text"])
        if snap["kind"]:
            seen["kind"] = snap["kind"]
        seen["bars"].append(float(snap["bar"].rstrip("%") or 0))
        sig = (snap["text"], snap["bar"], snap["note"])
        now = time.time()
        if sig != last_sig:
            seen["max_gap"] = max(seen["max_gap"], now - last_change)
            last_sig, last_change = sig, now
        if snap["err"]:
            seen["error"] = snap["err"]
            break
        if not snap["shown"]:
            break
        time.sleep(0.2)
    seen["secs"] = round(time.time() - t0, 1)
    return seen


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qemu", help="a real qemu-system-arm with the thd74 machine (default: the stand-in)")
    ap.add_argument("--updater", action="append", default=[], help="your own updater .exe (real mode), in order")
    ap.add_argument("--expect", help="comma-separated kinds expected for the --updater files (stock,frank,custom)")
    ap.add_argument("--port", type=int, default=6176)
    ap.add_argument("--chromium", default=shutil.which("chromium") or "/usr/bin/chromium")
    ap.add_argument("--shots", help="save screenshots here")
    ap.add_argument("--keep", action="store_true", help="keep the temporary folder (it holds the images!)")
    a = ap.parse_args()
    from playwright.sync_api import sync_playwright

    tmp = Path(tempfile.mkdtemp(prefix="thd74it-", dir="/tmp"))
    data, run = tmp / "data", tmp / "run"
    files = [Path(u) for u in a.updater]
    if a.qemu:
        qemu, panel_extra, boot_timeout = a.qemu, [], 300
    else:
        sys.path.insert(0, str(ROOT / "tests"))
        import fixture_updater as F
        qemu = tmp / "fakeqemu.py"
        qemu.write_text(FAKE_QEMU)
        qemu.chmod(0o755)
        files = [tmp / "TH-D74_V111_SYNTH.exe"]
        # random DATA makes the decode take a few seconds, as a real updater's does (~20 s on a laptop)
        segs = F.patch(F.frank_segments(), F.T.DATA, 0, F._rand(7, 0x1C0000))
        files[0].write_bytes(F.build(segs))
        panel_extra, boot_timeout = ["--no-sim"], 120
    expect = a.expect.split(",") if a.expect else ["custom"] * len(files)
    junk = tmp / "not_an_updater.exe"
    junk.write_bytes(b"MZ" + bytes(4096))
    shots = Path(a.shots) if a.shots else None
    if shots:
        shots.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env.pop("THD74_DATA", None)
    log = open(tmp / "panel.log", "w")
    srv = subprocess.Popen([sys.executable, str(HERE / "panel.py"), "--port", str(a.port), "--qemu", str(qemu),
                            "--data", str(data), "--run", str(run)] + panel_extra,
                           stdout=log, stderr=subprocess.STDOUT, start_new_session=True, env=env)
    try:
        for _ in range(50):
            try:
                state(a.port)
                break
            except OSError:
                time.sleep(0.2)
        with sync_playwright() as pw:
            br = pw.chromium.launch(executable_path=a.chromium, args=["--no-sandbox"])
            page = br.new_context(viewport={"width": 900, "height": 1100}).new_page()
            urls, errors = [], []
            page.on("request", lambda r: urls.append(r.url))
            page.on("pageerror", lambda e: errors.append(str(e)))
            page.on("dialog", lambda d: d.accept())
            page.goto(f"http://127.0.0.1:{a.port}/")
            page.wait_for_selector("#import:not(.hidden)", timeout=10000)
            check("import page opens by itself with no image", True)

            page.set_input_files("#import-file", str(junk))
            page.click("#import-go")
            page.wait_for_selector("#import-error:not(.hidden)", timeout=20000)
            err = page.text_content("#import-error")
            check("invalid file: refused in plain words", "not a TH-D74 firmware updater" in err, err)
            check("invalid file: Import button back", not page.is_disabled("#import-go"))
            if shots:
                page.screenshot(path=str(shots / "import_error.png"))

            names = []
            for n, (f, kind) in enumerate(zip(files, expect)):
                if n:
                    page.click("#import-open")
                    page.wait_for_selector("#import:not(.hidden)")
                page.set_input_files("#import-file", str(f))
                t0 = time.time()
                page.click("#import-go")
                shot = (lambda: page.screenshot(path=str(shots / f"import_{n}_boot.png"))) if shots else None
                seen = watch_import(page, a.port, boot_timeout + 60, shot)
                secs = round(time.time() - t0)
                tag = f"{f.name}"
                check(f"{tag}: no error", "error" not in seen, seen.get("error", ""))
                order = ["check", "decode", "build", "boot", "ready"]
                check(f"{tag}: steps shown in order", seen["steps"] == sorted(seen["steps"], key=order.index)
                      and {"decode", "build", "boot"} <= set(seen["steps"]), seen["steps"])
                check(f"{tag}: decode percentage shown", any(t.endswith("%") for t in seen["notes"]))
                check(f"{tag}: first boot seconds + countdown shown",
                      any("s left" in t or "finishing" in t for t in seen["notes"]))
                check(f"{tag}: Import button off while running", seen["button_off"])
                bars = [b for b in seen["bars"] if b > 0]
                check(f"{tag}: progress bar grows", bars and bars == sorted(bars) and bars[-1] >= 99,
                      f"{bars[:1]}..{bars[-1:]}")
                check(f"{tag}: page never still for more than 3 s", seen["max_gap"] <= 3.0,
                      f"longest {seen['max_gap']:.1f} s")
                words = {"stock": "stock Kenwood", "frank": "FrankenVerter-patched", "custom": "modified V1.11"}
                check(f"{tag}: classified as {kind}", words[kind] in seen["kind"], seen["kind"])
                st = {}
                for _ in range(100):
                    st = state(a.port)
                    if st["mode"] and st["importer"]["result"]:
                        break
                    time.sleep(0.2)
                res = st["importer"]["result"] or {}
                names.append(res.get("name"))
                sel = page.eval_on_selector("#image", "s => s.value")
                check(f"{tag}: imported in {secs} s, selected and started",
                      res.get("name") and st["mode"] == res["name"] and sel == res["name"],
                      f"mode {st['mode']}, selected {sel}, result {res}")
                if a.qemu:
                    t1 = time.time()
                    while time.time() - t1 < 120 and state(a.port)["phase"] != "ready":
                        time.sleep(1)
                    check(f"{tag}: the imported image boots", state(a.port)["phase"] == "ready",
                          f"{time.time() - t1:.0f} s")
                if shots:
                    page.screenshot(path=str(shots / f"import_{n}_done.png"))
            opts = page.eval_on_selector_all("#image option", "os => os.map(o => [o.value, o.textContent])")
            check("image list holds every import", sorted(names) == sorted(v for v, _ in opts), opts)
            if "stock" in names:
                check("stock first in the list", opts[0][0] == "stock", opts)

            # Delete the selected one
            victim = page.eval_on_selector("#image", "s => s.value")
            page.click("#delete")
            for _ in range(50):
                if victim not in [i["name"] for i in state(a.port)["images"]]:
                    break
                time.sleep(0.2)
            left = [i["name"] for i in state(a.port)["images"]]
            check("Delete removes the selected image", victim not in left and not (data / "images" / victim).exists(),
                  f"{victim} -> {left}")
            check("no page errors", not errors, "; ".join(errors[:3]))
            check("no request leaves 127.0.0.1", all(u.startswith(f"http://127.0.0.1:{a.port}/") for u in urls),
                  [u for u in urls if not u.startswith("http://127.0.0.1")][:3])
            br.close()
    finally:
        srv.terminate()                                    # our panel only; it stops its own QEMU
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
        if a.keep:
            print(f"kept {tmp}")
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    print("ALL PASSED" if not FAILS else f"{len(FAILS)} FAILED: {', '.join(FAILS)}")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
