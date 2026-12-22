#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Keep one thd74 QEMU running in the background and drive it step by step.

    emu/hmp_session.py start DIR [--flash SRC] [--gdb PORT] [--env K=V ...] [-- extra qemu args]
    emu/hmp_session.py cmd   DIR "HMP COMMAND" ["HMP COMMAND" ...]
    emu/hmp_session.py keys  DIR KEY [KEY ...] [--gap SECONDS]
    emu/hmp_session.py shot  DIR OUT.png [--scale N]
    emu/hmp_session.py power DIR            (power key press, as in the docs)
    emu/hmp_session.py stop  DIR

QUOTE ANY PATH YOU PASS TO AN HMP COMMAND. The monitor evaluates numeric arguments as EXPRESSIONS, so
`pmemsave 0x100000 /tmp/x.bin` is read as a division and answers "invalid char 't' in expression"; the file is
simply never written, and a script that only checks for the file sees it missing with no reason given. Write
`pmemsave 0xC2300000 0x100000 "/tmp/x.bin"` (2026-12-15).

`start` copies SRC (default emu/build/flash.k.bin) to DIR/flash.bin, because QEMU writes
its pflash file, and starts QEMU detached with an HMP monitor on DIR/mon.sock. Device
debug output goes to DIR/qemu.log, the PID to DIR/qemu.pid. Only that PID is ever
killed. --gdb opens a gdb stub on 127.0.0.1:PORT (use 1275 on the shared host).

KEY is a key name (MENU ENT AB UP DOWN LEFT RIGHT F MODE MONI MHZ MARK HASH 0-9) or a
hex code; each is sent as `qom-set /machine/ic730 tap CODE`, then the tool waits
--gap seconds (default 1.0). Stock firmware only: nothing here changes the firmware.
"""
import argparse
import os
import shutil
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
QEMU = ROOT / "qemu-machine/qemu-src/build/qemu-system-arm"
KEYS = {"MENU": 0x32, "ENT": 0x14, "AB": 0x31, "UP": 0x43, "DOWN": 0x42, "LEFT": 0x41,
        "RIGHT": 0x40, "F": 0x30, "MODE": 0x33, "MONI": 0x04, "MHZ": 0x00, "MARK": 0x10,
        "HASH": 0x20, "1": 0x03, "2": 0x13, "3": 0x23, "4": 0x02, "5": 0x12, "6": 0x22,
        "7": 0x01, "8": 0x11, "9": 0x21, "0": 0x10}


def hmp(d, *cmds, timeout=30.0):
    """Send HMP commands over DIR/mon.sock; return the text the monitor printed."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(str(Path(d) / "mon.sock"))
    out = b""

    def until_prompt():
        nonlocal out
        buf = b""
        while not buf.rstrip().endswith(b"(qemu)"):
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
        out += buf

    until_prompt()  # banner
    for c in cmds:
        s.sendall(c.encode() + b"\n")
        until_prompt()
    s.close()
    text = out.decode(errors="replace").replace("\r", "")
    lines = [ln.split("\x1b[K")[-1] for ln in text.split("\n")]
    return "\n".join(ln for ln in lines if ln.strip() and not ln.startswith("QEMU "))


def main():
    argv = sys.argv[1:]
    extra = argv[argv.index("--") + 1:] if "--" in argv else []
    argv = argv[:argv.index("--")] if "--" in argv else argv
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=["start", "cmd", "keys", "shot", "power", "stop"])
    ap.add_argument("dir", type=Path)
    ap.add_argument("args", nargs="*")
    ap.add_argument("--flash", type=Path, default=ROOT / "emu/build/flash.k.bin")
    ap.add_argument("--gdb", type=int)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--gap", type=float, default=1.0)
    ap.add_argument("--scale", type=int, default=2)
    a = ap.parse_args(argv)
    d = a.dir.resolve()

    if a.action == "start":
        d.mkdir(parents=True, exist_ok=True)
        shutil.copy(a.flash, d / "flash.bin")
        (d / "mon.sock").unlink(missing_ok=True)
        env = dict(os.environ)
        for kv in a.env:
            k, v = kv.split("=", 1)
            env[k] = v
        cmd = [str(QEMU), "-M", "thd74", "-drive", f"if=pflash,format=raw,file={d / 'flash.bin'}",
               "-display", "none", "-serial", "null", "-no-reboot",
               "-monitor", f"unix:{d / 'mon.sock'},server=on,wait=off", *extra]
        if a.gdb:
            cmd += ["-gdb", f"tcp:127.0.0.1:{a.gdb}"]
        log = open(d / "qemu.log", "w")
        p = subprocess.Popen(cmd, cwd=d, env=env, stdin=subprocess.DEVNULL, stdout=log,
                             stderr=subprocess.STDOUT, start_new_session=True)
        (d / "qemu.pid").write_text(str(p.pid))
        for _ in range(100):
            if (d / "mon.sock").exists():
                break
            time.sleep(0.1)
        print(f"qemu pid {p.pid}, monitor {d / 'mon.sock'}")
    elif a.action == "cmd":
        print(hmp(d, *a.args))
    elif a.action == "power":
        hmp(d, "qom-set /machine/gpio in0 0x0800a080")
        time.sleep(2)
        hmp(d, "qom-set /machine/gpio in0 0x8800a080")
    elif a.action == "keys":
        for k in a.args:
            code = KEYS.get(k.upper(), None)
            code = int(k, 16) if code is None else code
            hmp(d, f"qom-set /machine/ic730 tap {code:#x}")
            time.sleep(a.gap)
    elif a.action == "shot":
        from PIL import Image
        ppm = d / "shot.ppm"
        ppm.unlink(missing_ok=True)
        hmp(d, "screendump shot.ppm")  # relative: QEMU's cwd is DIR
        for _ in range(50):
            if ppm.exists() and ppm.stat().st_size > 0:
                break
            time.sleep(0.1)
        time.sleep(0.2)
        out = Path(a.args[0])
        if out.exists():
            sys.exit(f"{out} exists; not overwriting")
        im = Image.open(ppm)
        im.resize((im.width * a.scale, im.height * a.scale), Image.NEAREST).save(out)
        print(f"saved {out}")
    elif a.action == "stop":
        pid = int((d / "qemu.pid").read_text())
        try:
            hmp(d, "quit", timeout=5)
        except OSError:
            pass
        for _ in range(50):
            try:
                os.kill(pid, 0)
            except ProcessLookupError:
                break
            time.sleep(0.1)
        else:
            os.kill(pid, signal.SIGKILL)  # our own QEMU only
        print(f"stopped {pid}")


if __name__ == "__main__":
    main()
