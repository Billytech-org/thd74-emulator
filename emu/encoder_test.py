#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The tuning knob (encoder ENC1/ENC2) turns the frequency on the main screen, both ways.

    emu/encoder_test.py [--flash IMAGE] [--qemu QEMU] [--shots DIR] [--boot SECONDS]

Starts its own thd74 QEMU (display none, no gdb stub) on a copy of IMAGE in a temporary folder, waits for the
main screen, then turns the knob with `qom-set /machine/gpio encoder N` (qemu-machine/src/thd74.c) and compares
LCD screendumps:

  * +3 detents (clockwise) changes the screen;
  * -3 brings back the screen it started from (the firmware counted every detent, in both directions);
  * -3 again (counter-clockwise past the start) changes it to a third, different screen;
  * +3 brings back the start once more;
  * reading `encoder` after the turns gives 0 (every queued detent was played).

IMAGE defaults to the stock image the importer made ($THD74_DATA/images/stock/ready.bin, default data folder
~/.local/share/thd74-emulator). Exit 0 = all passed. Only the QEMU this test started is ever stopped (by PID).
"""
import argparse
import hashlib
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import hmp_session  # noqa: E402

DATA = Path(os.environ.get("THD74_DATA", Path.home() / ".local/share/thd74-emulator"))
# the LCD rows that show band A and band B (the status line on top carries the clock and is left out)
LCD_W, LCD_H, TOP = 240, 180, 16


def shot(d, name):
    ppm = d / f"{name}.ppm"
    ppm.unlink(missing_ok=True)
    hmp_session.hmp(d, f'screendump "{name}.ppm"')       # relative: QEMU's cwd is the run folder
    need = LCD_W * LCD_H * 3
    for _ in range(100):
        if ppm.exists() and ppm.stat().st_size >= need:
            break
        time.sleep(0.05)
    time.sleep(0.1)
    data = ppm.read_bytes()
    px = data[-need:]
    return hashlib.sha256(px[TOP * LCD_W * 3:]).hexdigest()[:16], ppm


def settled(d, name, timeout=8.0):
    """The screen after it stopped changing: two equal dumps 0.7 s apart."""
    end = time.time() + timeout
    h, p = shot(d, name)
    while time.time() < end:
        time.sleep(0.7)
        h2, p = shot(d, name)
        if h2 == h:
            return h, p
        h = h2
    return h, p


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--flash", type=Path, default=DATA / "images/stock/ready.bin")
    ap.add_argument("--qemu", type=Path, default=Path(os.environ.get("THD74_QEMU", hmp_session.QEMU)))
    ap.add_argument("--shots", type=Path, help="keep the LCD dumps (PPM) here")
    ap.add_argument("--boot", type=float, default=40.0, help="seconds to wait for the main screen")
    a = ap.parse_args()
    if not a.flash.exists():
        sys.exit(f"no image {a.flash} (tools/thd74_import.py makes one; or --flash)")
    if not a.qemu.exists():
        sys.exit(f"no QEMU {a.qemu} (qemu-machine/setup.sh; or --qemu)")

    d = Path(tempfile.mkdtemp(prefix="thd74-enc-"))
    shutil.copy(a.flash, d / "flash.bin")
    cmd = [str(a.qemu), "-M", "thd74", "-drive", f"if=pflash,format=raw,file={d / 'flash.bin'}",
           "-display", "none", "-serial", "null", "-no-reboot",
           "-monitor", f"unix:{d / 'mon.sock'},server=on,wait=off"]
    log = open(d / "qemu.log", "w")
    p = subprocess.Popen(cmd, cwd=d, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                         start_new_session=True)
    results = []

    def check(name, ok, detail=""):
        results.append(ok)
        print(f"{'PASS' if ok else 'FAIL'}  {name}" + (f"  ({detail})" if detail else ""))

    try:
        for _ in range(100):
            if (d / "mon.sock").exists() or p.poll() is not None:
                break
            time.sleep(0.1)
        if p.poll() is not None:
            sys.exit(f"QEMU exited at once: {(d / 'qemu.log').read_text()[-400:]}")
        # boot: wait for the main screen (the LCD stops changing), with a deadline and a liveness check
        end, prev, still = time.time() + a.boot, None, 0
        time.sleep(8)
        while time.time() < end and p.poll() is None:
            h, _ = shot(d, "boot")
            still = still + 1 if h == prev else 0
            prev = h
            if still >= 3:
                break
            time.sleep(1)
        if p.poll() is not None or still < 3:
            sys.exit("no settled main screen (QEMU " + ("exited" if p.poll() is not None else "still changing") + ")")

        def turn(n, name):
            hmp_session.hmp(d, f"qom-set /machine/gpio encoder {n}")
            time.sleep(0.5 + abs(n) * 0.03)
            return settled(d, name)

        h0, _ = settled(d, "start")
        h1, _ = turn(3, "cw3")
        check("+3 detents (clockwise) change the main screen", h1 != h0, f"{h0} -> {h1}")
        h2, _ = turn(-3, "back")
        check("-3 detents bring back the start screen", h2 == h0, f"{h1} -> {h2}")
        h3, _ = turn(-3, "ccw3")
        check("-3 more (counter-clockwise past the start) give a third screen", h3 not in (h0, h1), h3)
        h4, _ = turn(3, "back2")
        check("+3 bring back the start screen again", h4 == h0, h4)
        left = [w for w in hmp_session.hmp(d, "qom-get /machine/gpio encoder").split() if w != "(qemu)"]
        check("every queued detent was played (encoder reads 0)", left[-1:] == ["0"], " ".join(left))
        check("QEMU still running", p.poll() is None)
    finally:
        try:
            hmp_session.hmp(d, "quit", timeout=5)
        except OSError:
            pass
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)              # our own QEMU only (its own session)
        log.close()
        if a.shots:
            a.shots.mkdir(parents=True, exist_ok=True)
            for f in d.glob("*.ppm"):
                shutil.copy(f, a.shots / f.name)
        shutil.rmtree(d, ignore_errors=True)
    print(f"{sum(results)}/{len(results)} passed")
    sys.exit(0 if results and all(results) else 1)


if __name__ == "__main__":
    main()
