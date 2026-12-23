#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the thd74 machine and feed it a timed script of HMP monitor commands.

    emu/hmp_run.py [--flash FILE] [--fresh] [--serial BACKEND] STEP... [-- extra qemu args]

Each STEP is either "sleep SECONDS" or an HMP command, sent in order, for example:

    emu/hmp_run.py --fresh "sleep 150" \\
        "qom-set /machine/gpio in0 0x0800a080" "sleep 2" \\
        "qom-set /machine/gpio in0 0x8800a080" "sleep 30" \\
        "screendump emu/build/x.png" -- -no-reboot

"screendump X.png" is saved as PNG. The machine is stopped with "quit" at the end.
Only the QEMU started here is touched (it is killed by PID if it does not quit).
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
QEMU = os.environ.get("THD74_QEMU") or ROOT / "qemu-machine/qemu-src/build/qemu-system-arm"

argv = sys.argv[1:]
extra = argv[argv.index("--") + 1:] if "--" in argv else []
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--flash", type=Path, default=ROOT / "emu/build/flash.bin")
ap.add_argument("--fresh", action="store_true", help="copy the imported stock image (tools/thd74_import.py; "
                "$THD74_IMAGE overrides) over --flash first")
ap.add_argument("--serial", default="null", help="QEMU -serial backend for UART0 (default null)")
ap.add_argument("steps", nargs="*")
args = ap.parse_args(argv[:argv.index("--")] if "--" in argv else argv)

if args.fresh:
    sys.path.insert(0, str(ROOT / "tools"))
    import thd74_import
    src = Path(os.environ.get("THD74_IMAGE") or thd74_import.data_dir() / "images/stock/ready.bin")
    if not src.is_file():
        sys.exit(f"hmp_run.py: {src} is missing; import your own updater first (tools/thd74_import.py)")
    args.flash.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy(src, args.flash)

p = subprocess.Popen([QEMU, "-M", "thd74", "-drive", f"if=pflash,format=raw,file={args.flash}",
                      "-display", "none", "-serial", args.serial, "-monitor", "stdio", *extra],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
lines = []
reader = threading.Thread(target=lambda: lines.extend(p.stdout), daemon=True)
reader.start()  # drain output so QEMU never blocks on a full pipe


def send(cmd):
    print(f"[{time.strftime('%H:%M:%S')}] {cmd}", flush=True)
    p.stdin.write(cmd + "\n")
    p.stdin.flush()


try:
    with tempfile.TemporaryDirectory() as td:
        shots = []
        for step in args.steps:
            if p.poll() is not None:
                print(f"qemu exited ({p.returncode}) before: {step}")
                break
            if step.startswith("sleep "):
                time.sleep(float(step.split()[1]))
                continue
            if step.startswith("screendump ") and step.endswith(".png"):
                ppm = Path(td) / f"s{len(shots)}.ppm"
                shots.append((ppm, Path(step.split()[1])))
                step = f"screendump {ppm}"
            send(step)
        time.sleep(1)
        for ppm, png in shots:
            if ppm.exists():
                Image.open(ppm).save(png)
                print(f"saved {png}")
            else:
                print(f"no screendump for {png}")
        if p.poll() is None:
            send("quit")
            p.wait(timeout=30)
finally:
    if p.poll() is None:
        p.kill()  # our own QEMU only
        p.wait()
    reader.join(timeout=5)

for line in lines:
    # A device's stderr line can land right after the monitor prompt, on the same
    # line ("(qemu)     4.516 [submpu] ..."): strip the prompt, keep the rest.
    line = re.sub(r"^(\(qemu\) ?)+", "", line.split("\x1b[K")[-1]).strip()
    if line and not line.startswith("QEMU "):
        print(line)
