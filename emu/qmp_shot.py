#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Boot the thd74 machine, wait, and save the LCD as PNG (via HMP screendump).

    emu/qmp_shot.py OUT.png [--secs 20] [--scale 3] [-- extra qemu args]
Also prints CPU registers at capture time. Uses a fresh flash copy.
"""
import argparse
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
ap = argparse.ArgumentParser()
ap.add_argument("out", type=Path)
ap.add_argument("--secs", type=float, default=20)
ap.add_argument("--scale", type=int, default=3)
ap.add_argument("extra", nargs="*")
a = ap.parse_args()

with tempfile.TemporaryDirectory() as td:
    ppm = Path(td) / "s.ppm"
    p = subprocess.Popen([ROOT / "emu/run_qemu.sh", "--fresh", "-display", "none", "-serial", "null",
                          "-monitor", "stdio", *a.extra],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    time.sleep(a.secs)
    out, _ = p.communicate(f"info registers\nscreendump {ppm}\nquit\n", timeout=30)
    for line in out.splitlines():
        line = line.split("\x1b[K")[-1].strip()
        if line.startswith(("R0", "R1", "PSR", "qemu-system-arm:")):
            print(line)
    if not ppm.exists():
        sys.exit("no screendump (machine exited early?)")
    im = Image.open(ppm)
    im.resize((im.width * a.scale, im.height * a.scale), Image.NEAREST).save(a.out)
    print(f"saved {a.out} ({im.width}x{im.height} x{a.scale}) after {a.secs:g} s")
