# SPDX-License-Identifier: MIT
"""Windows launcher of the installed TH-D74 emulator (the Start-menu and Desktop shortcuts run it with pythonw).

    pythonw launch.py [--import] [--port 6074] [--no-browser] [--browser edge|default]

Starts the front panel (emu/panel/panel.py) in the background unless one of ours already answers, then opens
it in an Edge app window (or the default browser). The panel runs with --idle-exit, so closing the window
stops the emulator too: nothing is left running. --import opens the import page.

Port: 6074, or the next free one of 6075-6083 if something else (for example a WSL copy of the panel) holds it.
Data (images, working copies, the card, logs, the Edge profile): %LOCALAPPDATA%\\thd74-emulator (THD74_DATA).
"""
import argparse
import json
import os
import subprocess
import sys
import time
import urllib.request
import webbrowser
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]                       # the install folder (or the repository)
DETACHED = 0x00000008 | 0x00000200 | 0x08000000   # DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW


def data_dir():
    if os.environ.get("THD74_DATA"):
        return Path(os.environ["THD74_DATA"])
    return Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData/Local")) / "thd74-emulator"


def probe(port):
    """'ours' (a native panel), 'other' (something else answers or holds the port), or 'free'."""
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/state", timeout=1.5) as r:
            s = json.loads(r.read())
        return "ours" if s.get("platform") == "win32" and "importer" in s else "other"
    except (OSError, ValueError):
        pass
    import socket
    s = socket.socket()
    try:
        s.bind(("127.0.0.1", port))
        return "free"
    except OSError:
        return "other"
    finally:
        s.close()


def message(text):
    try:
        import ctypes
        ctypes.windll.user32.MessageBoxW(None, text, "TH-D74 emulator", 0x10)
    except (OSError, AttributeError):
        print(text, file=sys.stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--import", dest="imp", action="store_true", help="open the import page")
    ap.add_argument("--port", type=int, default=int(os.environ.get("THD74_PANEL_PORT", 6074)))
    ap.add_argument("--no-browser", action="store_true")
    ap.add_argument("--browser", choices=("edge", "default"), default="edge")
    ap.add_argument("--idle-exit", type=float, default=20)
    a = ap.parse_args()
    data = data_dir()
    (data / "run").mkdir(parents=True, exist_ok=True)
    port = None
    for p in range(a.port, a.port + 10):
        st = probe(p)
        if st == "ours":
            port = p
            break
        if st == "free":
            py = Path(sys.executable)
            pyw = py.with_name("pythonw.exe") if py.with_name("pythonw.exe").is_file() else py
            logf = open(data / "run" / "panel.log", "ab")
            subprocess.Popen([str(pyw), str(ROOT / "emu/panel/panel.py"), "--port", str(p), "--make-card",
                              "--idle-exit", str(a.idle_exit)], cwd=str(data), stdin=subprocess.DEVNULL,
                             stdout=logf, stderr=logf, creationflags=DETACHED, close_fds=True)
            for _ in range(60):
                time.sleep(0.25)
                if probe(p) == "ours":
                    port = p
                    break
            break
    if port is None:
        message("The TH-D74 emulator panel did not start. See %s" % (data / "run" / "panel.log"))
        return 1
    url = f"http://127.0.0.1:{port}/" + ("?import=1" if a.imp else "")
    if a.no_browser:
        print(url)
        return 0
    edge = [Path(os.environ.get(v, "")) / "Microsoft/Edge/Application/msedge.exe"
            for v in ("ProgramFiles(x86)", "ProgramFiles", "LOCALAPPDATA")]
    edge = next((e for e in edge if e.is_file()), None)
    if edge and a.browser == "edge":
        subprocess.Popen([str(edge), f"--app={url}", f"--user-data-dir={data / 'edge-profile'}",
                          "--no-first-run", "--no-default-browser-check", "--window-size=900,1000"],
                         creationflags=DETACHED, close_fds=True)
    else:
        webbrowser.open(url)
    return 0


if __name__ == "__main__":
    sys.exit(main())
