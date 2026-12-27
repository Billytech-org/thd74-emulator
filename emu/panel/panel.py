#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""TH-D74 emulator front panel: a small local web server that runs the thd74 QEMU machine and shows it.

    emu/panel/panel.py [--port 6074] [--data DIR] [--image NAME=PATH ...]

Open http://127.0.0.1:6074/ in a browser. The page starts and stops QEMU with the chosen flash image, shows the
LCD live (HMP screendump, 5 frames a second), and has the radio's keys as
buttons and keyboard shortcuts. PTT and the power key are press-and-hold.

* Binds to 127.0.0.1 only. Python standard library only.
* Each image runs on its own working copy (RUN/<name>/flash.bin), so settings you change on the radio stay
  between runs, as on a real radio. "Fresh copy" in the page (POST /api/reset) puts the original image back.
* A microSD card image at RUN/card.img (or --card) is inserted when present; without one the radio pops up
  "Mounting the microSD card is failed" at boot and waits for OK ([A/B]).
* Only the QEMU process this server started is ever stopped, by its PID. It never uses a gdb port.

Images: every image tools/thd74_import.py has made from your own updater (stock, frank, custom ones), from its
data folder (--data, default $THD74_DATA or the platform default, see that tool), with the labels it gave them;
then any emu/build/flash.<name>.bin; or only those given with --image NAME=PATH (repeatable). The importer's
images have had their first boot already, so their settings store is valid.

Sound: the DSP's speaker channel (audio-out channel 0, behind the radio's own volume and its AFBS/SPMI
speaker gate: QEMU -global thd74-dsp.audio-out-gate=on) streams through a FIFO to GET /api/audio, s16le mono
48 kHz, which the page plays with WebAudio after a click. Microphone: the page POSTs s16le 48 kHz blocks to
/api/mic while PTT is held; they go through a second FIFO into the DSP's mic input (audio-in, AXR0 slot 0).
Both need the C674x simulator (the default; not with --no-sim). See docs/PANEL.md.

Artwork: the page draws the radio from /art/layout.json (art image, LCD position, key hit areas, labels) and
loads /art/theme.css and /art/panel.js from emu/panel/art/ (or --art DIR) after its own files, so a skin
replaces or restyles the panel without touching this code. See emu/panel/art/README.md.

Transports: on Linux and WSL the monitor is a unix socket and the two audio streams are FIFOs; on Windows
(which has neither FIFOs nor AF_UNIX in Python) the monitor is QEMU's stdin/stdout (-monitor stdio: only
this process can talk to it, no port is opened) and audio runs over TCP connections QEMU opens to listeners
of this server on 127.0.0.1 (audio-out/audio-in tcp:127.0.0.1:PORT). --monitor and --audio pick either
on any platform (the Linux test runs both).

First run: with no image imported the page shows an import page: pick your own updater .exe (stock, patched
by FrankenVerter, or another valid V1.11 one; any order), the page uploads it to this server (127.0.0.1
only), which runs tools/thd74_import.py on it in the background (POST /api/import; the steps check, decode,
build, first boot, ready are in GET /api/state "importer", which the page polls), adds the image, selects it
and starts it. Importing a file of the same name again replaces its image (and its working copy); POST
/api/delete {"mode": NAME} deletes an imported image. --idle-exit SECS ends the server (and its QEMU) SECS
seconds after the last page has closed (the Windows launcher uses it, so nothing keeps running in the
background).

Security: binds to 127.0.0.1; requests whose Host is not 127.0.0.1/localhost:PORT, or whose Origin is another
site, are refused (a web page elsewhere must not drive the radio). --test-hooks adds /api/test (ADC and
audio-in file), for emu/panel/panel_test.py only.
"""
import array
import queue
import select
import argparse
import contextlib
import hashlib
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import tempfile
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
LCD_W, LCD_H = 240, 180

# Key matrix codes of the thd74 machine's keypad controller (qemu-machine/src/thd74_ic730.c).
KEYS = {"MODE": 0x33, "MENU": 0x32, "AB": 0x31, "F": 0x30, "MONI": 0x04, "UP": 0x43, "DOWN": 0x42,
        "LEFT": 0x41, "RIGHT": 0x40, "ENT": 0x14, "1": 0x03, "2": 0x13, "3": 0x23, "4": 0x02, "5": 0x12,
        "6": 0x22, "7": 0x01, "8": 0x11, "9": 0x21, "0": 0x10, "STAR": 0x00, "HASH": 0x20}
# GPIO bank 0/1 input word (thd74.c): idle = all released, PLLs locked; PTT = GP0[7] low, power = GPIO1[15] low.
GPIO_IDLE, GPIO_PTT, GPIO_POWER = 0x8800A080, 0x00000080, 0x80000000
LABELS = {"stock": "Stock firmware", "frank": "Frank Mode"}
KINDS = {}                                                 # imported image name -> stock / frank / custom
# LCD grab period. Not faster than 0.2 s: HMP commands at 30-50 ms intervals were seen to end in a firmware
# watchdog reset about a minute later (each command pauses the machine briefly).
GRAB_PERIOD = 0.2
RATE = 48000                                               # McASP frame rate of the DSP's audio
F_SETPIPE_SZ = 1031
WINDOWS = os.name == "nt"
if not WINDOWS:
    import fcntl
# Windows: no console window for QEMU when the panel runs under pythonw
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
MAX_UPDATER = 64 << 20                                     # /api/import upload limit
# --radio: which radio this panel drives (one QEMU binary has both machines, -M thd74 and -M thd75)
RADIO = "d74"
RADIOS = {"d74": {"machine": "thd74", "model": "TH-D74", "version": "V1.11", "port": 6074},
          "d75": {"machine": "thd75", "model": "TH-D75", "version": "V1.03", "port": 6075}}


def tcp_listener():
    """A listening TCP socket on 127.0.0.1 with a free port, for one QEMU audio connection."""
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.bind(("127.0.0.1", 0))
    ls.listen(2)
    return ls


class SpeakerStream:
    """Reads the DSP's audio-out FIFO (s32le frames of 4 channels) and fans one channel out as s16le mono:
    0 = speaker (the default), 1 = transmit modulation, 2 = Bluetooth headset (emu/audio_out.py names)."""

    def __init__(self, fifo, tcp=False):
        self.fifo = Path(fifo)
        self.fd = self.ls = self.conn = None
        if tcp:
            # QEMU's DSP thread connects to us (audio-out tcp:127.0.0.1:PORT)
            self.ls = tcp_listener()
            self.target = "tcp:127.0.0.1:%d" % self.ls.getsockname()[1]
        else:
            self.fifo.unlink(missing_ok=True)
            os.mkfifo(self.fifo, 0o600)
            # Reader first and non-blocking: QEMU opens its end with O_NONBLOCK, which needs a reader.
            self.fd = os.open(self.fifo, os.O_RDONLY | os.O_NONBLOCK)
            self.target = str(self.fifo)
        self.subs, self.lock = [], threading.Lock()
        self.frames, self.t0, self.rate = 0, time.time(), 0.0
        self._rate_mark = (time.time(), 0)
        self.alive = True
        threading.Thread(target=self._run, daemon=True).start()

    def subscribe(self, ch=0):
        q = queue.Queue(maxsize=400)                       # ~0.5 s of 64-frame blocks
        with self.lock:
            self.subs.append((q, ch))
        return q

    def unsubscribe(self, q):
        with self.lock:
            self.subs = [e for e in self.subs if e[0] is not q]

    def _read(self, carry):
        """The next bytes from QEMU (b"" if none yet); a new TCP connection replaces the old one."""
        if self.ls is None:
            r, _, _ = select.select([self.fd], [], [], 0.5)
            return os.read(self.fd, 65536) if r else b"", carry
        socks = [self.ls] + ([self.conn] if self.conn else [])
        r, _, _ = select.select(socks, [], [], 0.5)
        if self.ls in r:
            c, _ = self.ls.accept()
            if self.conn:
                self.conn.close()
            self.conn, carry = c, b""                      # a new stream starts on a frame boundary
            return b"", carry
        if self.conn in r:
            data = self.conn.recv(65536)
            if not data:                                   # QEMU closed it (audio-out reset, QEMU stopped)
                self.conn.close()
                self.conn = None
            return data, carry
        return b"", carry

    def _run(self):
        carry = b""
        while self.alive:
            try:
                data, carry = self._read(carry)
            except OSError:
                if not self.alive:
                    break
                time.sleep(0.05)
                continue
            if not data:                                   # writer closed (QEMU stopped or audio-out reset)
                if self.ls is None:
                    time.sleep(0.05)
                continue
            data = carry + data
            n = len(data) // 16 * 16
            carry = data[n:]
            # s32le channel c -> its top 16 bits: int16 number 2c+1 of every 8 (little-endian host).
            words = array.array("h", data[:n])
            pcm = {}
            self.frames += n // 16
            now = time.time()
            t, f = self._rate_mark
            if now - t >= 2.0:
                self.rate, self._rate_mark = (self.frames - f) / (now - t), (now, self.frames)
            with self.lock:
                subs = list(self.subs)
            for q, ch in subs:
                if ch not in pcm:
                    pcm[ch] = words[2 * ch + 1::8].tobytes()
                try:
                    q.put_nowait((now, pcm[ch]))
                except queue.Full:                         # a stalled client loses audio, never the DSP
                    try:
                        q.get_nowait()
                        q.put_nowait((now, pcm[ch]))
                    except (queue.Empty, queue.Full):
                        pass

    def close(self):
        self.alive = False
        for c in (self.conn, self.ls):
            if c:
                c.close()
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fifo.unlink(missing_ok=True)


class MicStream:
    """The browser's microphone into the DSP's mic input: a FIFO that QEMU reads as data arrives, or (tcp) a
    connection QEMU opens to us when audio-in is set to tcp:127.0.0.1:PORT."""

    def __init__(self, fifo, tcp=False):
        self.fifo = Path(fifo)
        self.fd = self.ls = self.conn = None
        self.samples = self.dropped = 0
        if tcp:
            self.ls = tcp_listener()
            self.target = "tcp:127.0.0.1:%d" % self.ls.getsockname()[1]
            self.alive, self.carry = True, b""
            threading.Thread(target=self._accept, daemon=True).start()
            return
        self.fifo.unlink(missing_ok=True)
        os.mkfifo(self.fifo, 0o600)
        # Read-write keeps the FIFO open without a peer; it also lets us drain what the DSP has not taken.
        self.fd = os.open(self.fifo, os.O_RDWR | os.O_NONBLOCK)
        try:
            fcntl.fcntl(self.fd, F_SETPIPE_SZ, 16384)       # at most ~170 ms queued in the pipe
        except OSError:
            pass
        self.target = str(self.fifo)

    def _accept(self):
        while self.alive:
            try:
                c, _ = self.ls.accept()
            except OSError:
                break
            c.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8192)   # with QEMU's 8 KB: ~170 ms at most
            c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            c.setblocking(False)
            old, self.conn, self.carry = self.conn, c, b""
            if old:
                old.close()

    def write(self, pcm):
        pcm = pcm[:len(pcm) // 2 * 2]
        if self.ls is None:
            try:
                n = os.write(self.fd, pcm)
                self.samples += n // 2
                self.dropped += (len(pcm) - n) // 2
            except BlockingIOError:                        # the DSP is behind: drop, keep latency bounded
                self.dropped += len(pcm) // 2
            return
        conn = self.conn
        if conn is None:                                   # QEMU has not connected yet
            self.dropped += len(pcm) // 2
            return
        # A stream socket may take an odd number of bytes: the sample's second byte goes first next time.
        data, had = self.carry + pcm, len(self.carry)
        try:
            n = conn.send(data)
        except (BlockingIOError, InterruptedError):        # the DSP is behind: drop, keep latency bounded
            n = 0
        except OSError:
            n, had = 0, 0
        if n < had:
            self.carry = data[n:had]
        else:
            self.carry = data[n:n + 1] if (n - had) % 2 else b""
        n = max(0, n - had)
        self.samples += (n + 1) // 2
        self.dropped += (len(pcm) - n) // 2

    def drain(self):
        """Throw away what the DSP has not read. A FIFO is drained here; a TCP stream is closed instead
        (Radio.button sets audio-in to "-", so QEMU drops what it holds and connects again on the next PTT)."""
        if self.fd is None:
            return
        try:
            while os.read(self.fd, 65536):
                pass
        except BlockingIOError:
            pass

    def close(self):
        self.alive = False
        for c in (self.conn, self.ls):
            if c:
                c.close()
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fifo.unlink(missing_ok=True)


def log(*a):
    if sys.stderr is not None:                                 # pythonw without a log file has none
        print(time.strftime("%H:%M:%S"), *a, file=sys.stderr, flush=True)


class Monitor:
    """One persistent connection to QEMU's HMP monitor (a unix socket)."""

    def __init__(self, path):
        self.path, self.sock, self.lock = str(path), None, threading.Lock()

    def _connect(self):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(10)
        s.connect(self.path)
        self.sock = s
        self._read_prompt()                                    # banner

    def _read_prompt(self):
        buf = b""
        while not buf.rstrip().endswith(b"(qemu)"):
            chunk = self.sock.recv(65536)
            if not chunk:
                raise OSError("monitor closed")
            buf += chunk
        return buf

    def cmd(self, c):
        with self.lock:
            for attempt in (0, 1):
                try:
                    if self.sock is None:
                        self._connect()
                    self.sock.sendall(c.encode() + b"\n")
                    out = self._read_prompt().decode(errors="replace").replace("\r", "")
                    lines = [ln.split("\x1b[K")[-1] for ln in out.split("\n")]
                    return "\n".join(ln for ln in lines[1:-1] if ln.strip())
                except OSError:
                    self.close()
                    if attempt:
                        raise

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
        self.sock = None


class StdioMonitor(Monitor):
    """QEMU's monitor on its own stdin/stdout (-monitor stdio): no socket at all, so only this process can use
    it. Used on Windows, where Python has no AF_UNIX and a TCP monitor would be open to every local program
    (and to cross-protocol requests from web pages)."""

    def __init__(self, proc):
        super().__init__("stdio")
        self.proc, self.q, self.pending = proc, queue.Queue(), b""
        self.banner = False
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        fd = self.proc.stdout.fileno()
        while True:
            try:
                b = os.read(fd, 65536)
            except OSError:
                b = b""
            self.q.put(b)
            if not b:
                return

    def _read_prompt(self):
        buf, deadline = self.pending, time.time() + 10
        self.pending = b""
        while not buf.rstrip().endswith(b"(qemu)"):
            try:
                chunk = self.q.get(timeout=max(0.01, deadline - time.time()))
            except queue.Empty:
                raise OSError("monitor timeout")
            if not chunk:
                self.q.put(b"")                                # stays closed
                raise OSError("monitor closed")
            buf += chunk
        return buf

    def cmd(self, c):
        with self.lock:
            if self.proc.poll() is not None:
                raise OSError("monitor closed")
            if not self.banner:
                self._read_prompt()
                self.banner = True
            self.proc.stdin.write(c.encode() + b"\n")
            self.proc.stdin.flush()
            out = self._read_prompt().decode(errors="replace").replace("\r", "")
            lines = [ln.split("\x1b[K")[-1] for ln in out.split("\n")]
            return "\n".join(ln for ln in lines[1:-1] if ln.strip())

    def close(self):
        pass


class KillOnClose:
    """Windows: a job object that ends QEMU when this server ends, however it ends (closed, killed, crashed),
    so no emulator is left running in the background. Elsewhere QEMU gets its own session and the server
    stops it on exit."""

    def __init__(self):
        self.job = None
        if not WINDOWS:
            return
        try:
            import ctypes
            from ctypes import wintypes
            k32 = ctypes.WinDLL("kernel32", use_last_error=True)

            class Basic(ctypes.Structure):
                _fields_ = [("a", ctypes.c_int64), ("b", ctypes.c_int64), ("LimitFlags", wintypes.DWORD),
                            ("c", ctypes.c_size_t), ("d", ctypes.c_size_t), ("e", wintypes.DWORD),
                            ("f", ctypes.c_size_t), ("g", wintypes.DWORD), ("h", wintypes.DWORD)]

            class Ext(ctypes.Structure):
                _fields_ = [("Basic", Basic), ("Io", ctypes.c_uint64 * 6), ("p", ctypes.c_size_t),
                            ("q", ctypes.c_size_t), ("r", ctypes.c_size_t), ("s", ctypes.c_size_t)]
            k32.CreateJobObjectW.restype = wintypes.HANDLE
            k32.OpenProcess.restype = wintypes.HANDLE
            job = k32.CreateJobObjectW(None, None)
            info = Ext()
            info.Basic.LimitFlags = 0x2000                     # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if job and k32.SetInformationJobObject(wintypes.HANDLE(job), 9, ctypes.byref(info), ctypes.sizeof(info)):
                self.job, self.k32 = job, k32
                # this server joins the job too, so every QEMU it starts (the radio, the importer's first
                # boot) is in it from birth; the only handle is ours, and it closes when this process ends
                k32.GetCurrentProcess.restype = wintypes.HANDLE
                k32.AssignProcessToJobObject(wintypes.HANDLE(job), wintypes.HANDLE(k32.GetCurrentProcess()))
        except (OSError, AttributeError, ValueError):
            self.job = None

    def add(self, pid):
        if not self.job:
            return
        h = self.k32.OpenProcess(0x0101, False, pid)           # PROCESS_SET_QUOTA | PROCESS_TERMINATE
        if h:
            from ctypes import wintypes
            self.k32.AssignProcessToJobObject(wintypes.HANDLE(self.job), wintypes.HANDLE(h))
            self.k32.CloseHandle(wintypes.HANDLE(h))


class Radio:
    """The one emulated radio this server drives."""

    def __init__(self, qemu, images, run, sim, extra, card=None, monitor="unix", audio="fifo"):
        self.qemu, self.images, self.run, self.sim, self.extra = qemu, images, Path(run), sim, extra
        self.monitor_kind, self.audio_tcp = monitor, audio == "tcp"
        self.job = KillOnClose()
        self.card = Path(card) if card else self.run / "card.img"
        self.lock = threading.RLock()
        self.proc = self.mon = None
        self.mode = None
        self.started = self.ready_at = None
        self.gpio = GPIO_IDLE
        self.frame, self.seq, self.frame_hash = None, 0, None
        self.cond = threading.Condition()
        self.boot = BootWatch()
        self.last_error = ""
        self.boot_secs = {}                                    # measured boot times, per image
        self.speaker = self.mic = None
        self.audio_attached = False                            # audio-out is streaming into self.speaker
        self.ain = ""                                          # what audio-in plays now ("" = nothing)
        self.ptt = False
        threading.Thread(target=self._grabber, daemon=True).start()

    # ------------------------------------------------------------------ process
    def start(self, mode):
        with self.lock:
            if mode not in self.images:
                raise ValueError(f"unknown image {mode!r}")
            if self.running():
                if self.mode == mode:
                    return
                self.stop()
            d = self.run / mode
            d.mkdir(parents=True, exist_ok=True)
            flash = d / "flash.bin"
            if not flash.exists():
                self._copy(self.images[mode], flash)
            sock = d / "mon.sock"
            cmd = [self.qemu, "-M", RADIOS[RADIO]["machine"], "-drive", f"if=pflash,format=raw,file={flash}",
                   "-display", "none", "-serial", "null", "-no-reboot"]
            if self.monitor_kind == "stdio":
                cmd += ["-monitor", "stdio"]
            else:
                sock.unlink(missing_ok=True)
                cmd += ["-monitor", f"unix:{sock},server=on,wait=off"]
            self._close_audio()
            if self.sim:
                cmd += ["-global", "thd74-dsp.sim=on", "-global", "thd74-dsp.audio-out-gate=on"]
                self.speaker = SpeakerStream(d / "speaker.fifo", self.audio_tcp)
                self.mic = MicStream(d / "mic.fifo", self.audio_tcp)
            self.audio_attached, self.ain = False, ""
            if self.card.exists():                             # without a card the radio shows a mount error
                cmd += ["-drive", f"if=sd,format=raw,file={self.card}"]
            cmd += self.extra
            logf = open(d / "qemu.log", "w")
            stdio = self.monitor_kind == "stdio"
            self.proc = subprocess.Popen(cmd, cwd=d, stdin=subprocess.PIPE if stdio else subprocess.DEVNULL,
                                         stdout=subprocess.PIPE if stdio else logf, stderr=logf,
                                         start_new_session=not WINDOWS, creationflags=NO_WINDOW)
            logf.close()
            self.job.add(self.proc.pid)
            (d / "qemu.pid").write_text(str(self.proc.pid))
            self.mode = mode                                   # the grabber reads it if QEMU exits at once
            log(f"started {mode} qemu pid {self.proc.pid}")
            if stdio:
                self.mon = StdioMonitor(self.proc)
            else:
                for _ in range(100):
                    if sock.exists():
                        break
                    time.sleep(0.1)
                self.mon = Monitor(sock)
            self.mode, self.started, self.ready_at = mode, time.time(), None
            self.gpio = GPIO_IDLE
            self.boot = BootWatch()
            self.last_error = ""
        # Power the radio on as a person would: hold the power key for two seconds.
        threading.Thread(target=self._power_pulse, args=(2.0,), daemon=True).start()

    def _power_pulse(self, secs):
        time.sleep(0.5)
        self.button("POWER", True)
        time.sleep(secs)
        self.button("POWER", False)

    @staticmethod
    def _copy(src, dst):
        tmp = dst.with_suffix(".tmp")
        with open(src, "rb") as f, open(tmp, "wb") as g:
            while True:
                b = f.read(1 << 20)
                if not b:
                    break
                g.write(b)
        os.replace(tmp, dst)

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    def stop(self):
        with self.lock:
            p, self.proc = self.proc, None
            if p is None:
                return
            try:
                if self.mon and p.poll() is None:
                    self.mon.cmd("quit")
            except OSError:
                pass
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()                                       # our own QEMU only (by its handle)
                p.wait(5)
            if self.mon:
                self.mon.close()
            self._close_audio()
            log(f"stopped {self.mode} qemu pid {p.pid}")
            self.mon = None
            self.started = self.ready_at = None

    def _close_audio(self):
        for a in (self.speaker, self.mic):
            if a:
                a.close()
        self.speaker = self.mic = None
        self.audio_attached = False

    def _attach_audio(self):
        """audio-out needs the DSP simulator's core, which exists once the ARM has released the DSP."""
        try:
            out = self.hmp(f"qom-set /machine/dsp audio-out {self.speaker.target}")
        except (OSError, RuntimeError):
            return
        if not out.strip():
            self.audio_attached = True
            log("speaker stream attached")

    def set_audio_in(self, path):
        if path != self.ain:
            out = self.hmp(f"qom-set /machine/dsp audio-in {path or '-'}")   # no such file = stop
            if out.strip():
                raise RuntimeError(out.strip())
            self.ain = path

    def mic_write(self, pcm):
        """Microphone samples from the page. Only while PTT is held: in receive the same DSP input is the
        FM detector, so stray mic audio would play as a received signal."""
        if not self.mic or not self.ptt:
            return False
        self.set_audio_in(self.mic.target)
        self.mic.write(pcm)
        return True

    def reset_image(self, mode):
        with self.lock:
            if self.running() and self.mode == mode:
                self.stop()
            flash = self.run / mode / "flash.bin"
            flash.unlink(missing_ok=True)

    def forget_image(self, mode):
        """Stop it if it runs and delete its working folder (RUN/<mode>: flash copy, logs)."""
        with self.lock:
            if self.running() and self.mode == mode:
                self.stop()
            d = self.run / mode
            if d.is_dir() and d.parent == self.run:
                shutil.rmtree(d, ignore_errors=True)

    # ------------------------------------------------------------------ inputs
    def hmp(self, c):
        mon = self.mon
        if mon is None or not self.running():
            raise RuntimeError("the emulator is not running")
        return mon.cmd(c)

    def key(self, name, down):
        code = KEYS[name]
        self.hmp(f"qom-set /machine/ic730 {'down' if down else 'up'} {code:#04x}")

    def button(self, name, down):
        bit = {"PTT": GPIO_PTT, "POWER": GPIO_POWER}[name]
        with self.lock:
            self.gpio = (self.gpio & ~bit) if down else (self.gpio | bit)
            self.hmp(f"qom-set /machine/gpio in0 {self.gpio:#010x}")
            if name == "PTT":
                self.ptt = down
                if not down and self.mic:
                    self.mic.drain()                       # what the DSP has not taken is dropped
                    if self.audio_tcp and self.ain == self.mic.target:
                        self.set_audio_in("")              # QEMU drops its buffer; reconnects on the next PTT

    def volume(self, value):
        self.hmp(f"qom-set /machine/adc ch3 {max(0, min(255, int(value)))}")

    def encoder(self, steps):
        """Turn the tuning knob: steps detents, + = clockwise (qemu-machine/src/thd74.c, GP6[10]/GP6[11];
        the TH-D75 machine plays half a quadrature cycle per detent, as its firmware counts both ENC2 edges)."""
        n = max(-64, min(64, int(steps)))
        if n:
            self.hmp(f"qom-set /machine/gpio encoder {n}")

    # ------------------------------------------------------------------ screen
    def _grab(self):
        d = self.run / self.mode
        ppm = d / "lcd.ppm"
        try:
            ppm.unlink(missing_ok=True)
        except OSError:                                        # Windows: still open for a moment
            pass
        self.hmp("screendump lcd.ppm")                         # relative: QEMU's cwd is the run directory
        need = LCD_W * LCD_H * 3
        for _ in range(40):
            try:
                data = ppm.read_bytes()
            except FileNotFoundError:
                data = b""
            m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data)
            if m and len(data) - m.end() >= int(m[1]) * int(m[2]) * 3:
                w, h = int(m[1]), int(m[2])
                if w * h * 3 == need:
                    return data[m.end():m.end() + need]
                return None
            time.sleep(0.02)
        return None

    def _grabber(self):
        while True:
            t0 = time.time()
            if self.running() and self.mon is not None:
                if self.speaker and not self.audio_attached and time.time() - self.started > 1:
                    self._attach_audio()
                try:
                    rgb = self._grab()
                except (OSError, RuntimeError):
                    rgb = None
                if rgb:
                    h = hashlib.sha1(rgb).digest()
                    if h != self.frame_hash:
                        with self.cond:
                            self.frame, self.frame_hash = rgb, h
                            self.seq += 1
                            self.cond.notify_all()
                    if self.ready_at is None and self.boot.feed(rgb, h, time.time() - self.started):
                        self.ready_at = time.time()
                        self.boot_secs[self.mode] = round(self.ready_at - self.started)
                        log(f"{self.mode}: main screen after {self.boot_secs[self.mode]} s")
            elif self.proc is not None and self.proc.poll() is not None:
                log(f"qemu exited with {self.proc.returncode}")
                try:
                    tail = (self.run / self.mode / "qemu.log").read_text(errors="replace")[-2000:]
                except OSError:
                    tail = ""
                if "audio-out-gate" in tail:
                    self.last_error = ("This QEMU build predates the panel's sound support. Rebuild it "
                                       "(qemu-machine/setup.sh build), or start the panel with --no-sim.")
                elif "software reset" in tail:
                    self.last_error = "The radio reset itself (firmware software reset). Press Start to power it on again."
                else:
                    self.last_error = f"The emulator stopped (exit code {self.proc.returncode})."
                self.proc = None
                self.started = self.ready_at = None
                self._close_audio()
            time.sleep(max(0.05, GRAB_PERIOD - (time.time() - t0)))

    def state(self):
        run = self.running()
        phase = "off" if not run else ("ready" if self.ready_at else "booting")
        return {"phase": phase, "mode": self.mode if run else None,
                "elapsed": round(time.time() - self.started) if run and self.started else 0,
                "boot_secs": self.boot_secs, "seq": self.seq, "error": self.last_error,
                "ptt": run and not self.gpio & GPIO_PTT,
                "audio": {"streaming": bool(run and self.audio_attached), "rate": round(self.speaker.rate)
                          if run and self.speaker else 0,
                          "mic_samples": self.mic.samples if run and self.mic else 0},
                "images": [{"name": n, "label": LABELS.get(n, n), "kind": KINDS.get(n, ""),
                            "imported": n in KINDS} for n in self.images],
                "platform": sys.platform, "radio": RADIO, "importer": IMPORT.state()}


class Importer:
    """POST /api/import: the page uploads the user's own updater; tools/thd74_import.py turns it into an image
    (check, decode, build, first boot) in a background thread, and reports each step for GET /api/state.
    Nothing is kept but what the importer writes into the data folder: the uploaded copy is deleted when the
    import ends. on_done(name) runs after a successful import (the server selects and starts the image)."""

    BOOT_EXPECTED = 32                                     # seconds; replaced by the last measured first boot

    def __init__(self):
        self.lock = threading.Lock()
        self.data, self.qemu, self.on_done = None, None, None
        self.boot_expected = self.BOOT_EXPECTED
        self._clear()

    def _clear(self):
        self.running, self.log, self.result, self.error = False, [], None, ""
        self.step, self.fraction, self.seconds, self.kind, self.started, self.file = None, 0.0, 0, None, 0, ""

    def state(self):
        ti = thd74_import()
        with self.lock:
            return {"running": self.running, "log": self.log[-30:], "result": self.result, "error": self.error,
                    "available": self.qemu is not None, "file": self.file,
                    "steps": [{"key": k, "label": v} for k, v in ti.STEPS], "step": self.step,
                    "fraction": self.fraction, "seconds": self.seconds, "boot_expected": self.boot_expected,
                    "kind": self.kind, "elapsed": round(time.time() - self.started) if self.running else 0}

    def start(self, raw, filename):
        if self.qemu is None:
            raise RuntimeError("importing is not available (no data folder or QEMU)")
        with self.lock:
            if self.running:
                raise RuntimeError("an import is already running")
            self._clear()
            self.running, self.step, self.started = True, "check", time.time()
        try:
            base = Path(self.data) if self.data else thd74_import().data_dir()
            base.mkdir(parents=True, exist_ok=True)
            name = re.sub(r"[^\w.-]", "_", Path(filename or "updater.exe").name)[:80] or "updater.exe"
            self.file = name
            tmp = Path(tempfile.mkdtemp(prefix="upload-", dir=base)) / name   # keeps the user's file name
            tmp.write_bytes(raw)
        except OSError:
            with self.lock:
                self.running = False
            raise
        self._job = (tmp, name)

    def go(self):
        """Start the import start() prepared. Called after the answer to the upload has gone out: the decode
        keeps the CPU busy, and the page should see its first step at once."""
        job, self._job = getattr(self, "_job", None), None
        if job:
            threading.Thread(target=self._run, args=job, daemon=True).start()

    def _say(self, *a):
        with self.lock:
            self.log.append(" ".join(str(x) for x in a))
        log("import:", *a)

    def _progress(self, step, **info):
        with self.lock:
            if step != self.step:
                self.fraction, self.seconds = 0.0, 0
            self.step = step
            if "fraction" in info:
                self.fraction = info["fraction"]
            if "seconds" in info:
                self.seconds = info["seconds"]
            if "kind" in info:
                self.kind = {"kind": info["kind"], "text": info["kind_text"], "label": info["label"],
                             "name": info["name"]}

    def _run(self, tmp, name):
        ti = thd74_import()
        ok = None
        try:
            self._say(f"checking {name} ({tmp.stat().st_size} bytes) ...")
            args = ti.main_args([str(tmp), "--qemu", self.qemu, "--radio", RADIO] + (["--data", self.data] if self.data else []))
            d = ti.import_updater(args, log=self._say, progress=self._progress)
            meta = json.loads((d / "image.json").read_text())
            secs = meta.get("first_boot", {}).get("secs")
            with self.lock:
                self.result = {"name": d.name, "label": meta.get("label"), "kind": meta.get("mode")}
                if secs:
                    self.boot_expected = int(secs)
            ok = d.name
        except ti.Refused as e:
            with self.lock:
                self.error = str(e)[:1].upper() + str(e)[1:] + "."
            self._say("REFUSED:", e)
        except Exception as e:                                 # report anything else to the page, too
            with self.lock:
                self.error = f"The import stopped with an unexpected error ({type(e).__name__}: {e})."
            self._say("failed:", self.error)
        finally:
            tmp.unlink(missing_ok=True)
            try:
                tmp.parent.rmdir()
            except OSError:
                pass
            if self.on_done:
                try:
                    self.on_done(ok)
                except Exception as e:                         # the image is imported; starting it failed
                    self._say("could not start it:", e)
            with self.lock:
                self.running = False


def thd74_import():
    if str(ROOT / "tools") not in sys.path:
        sys.path.insert(0, str(ROOT / "tools"))
    import thd74_import as ti
    return ti


IMPORT = Importer()


class Presence:
    """--idle-exit: the page holds GET /api/presence open; when the last one closes and none comes back within
    the grace time, the server stops its QEMU and exits."""

    def __init__(self):
        self.lock, self.open, self.since, self.seen = threading.Lock(), 0, time.time(), False

    def enter(self):
        with self.lock:
            self.open += 1
            self.seen = True

    def leave(self):
        with self.lock:
            self.open -= 1
            self.since = time.time()

    def watch(self, radio, grace, first=120):
        while True:
            time.sleep(1)
            with self.lock:
                idle = self.open == 0 and time.time() - self.since > (grace if self.seen else first)
            if idle and not IMPORT.state()["running"]:
                log(f"no page open for {grace} s: stopping")
                radio.stop()
                os._exit(0)


PRESENCE = Presence()


class BootWatch:
    """Decides when the radio has reached its operating screen.

    The boot runs: blank LCD -> opening picture (a full-colour still, about 1 s) -> blank -> the operating
    screen, which is then drawn in pieces (icons appear over the first seconds). Ready = the opening picture
    has been seen and a later, different, non-blank screen has held still for STILL seconds. If the opening
    picture is never caught (a slow grab), any non-blank screen still for STILL seconds after FALLBACK seconds
    counts. Measured on a 12-thread laptop under WSL: opening picture at 3 s, operating screen at 4-5 s."""
    STILL, FALLBACK, PICTURE_COLOURS = 2.0, 60.0, 60

    def __init__(self):
        self.h, self.since, self.opening = None, None, None

    @staticmethod
    def colours(rgb):
        return len({rgb[i:i + 3] for i in range(0, len(rgb), 3 * 37)})

    def feed(self, rgb, h, elapsed):
        if h != self.h:
            self.h, self.since = h, elapsed
            if self.opening is None and self.colours(rgb) >= self.PICTURE_COLOURS:
                self.opening = h
            return False
        if elapsed - self.since < self.STILL or self.colours(rgb) < 2 or h == self.opening:
            return False
        return self.opening is not None or elapsed >= self.FALLBACK


class Handler(BaseHTTPRequestHandler):
    radio = None
    static = HERE / "static"
    art = HERE / "art"
    port = 6074
    test_hooks = False
    reload = None                                          # set when the import page is on
    protocol_version = "HTTP/1.1"

    def _local(self):
        """Refuse DNS-rebinding (foreign Host) and cross-site requests (foreign Origin)."""
        hosts = {f"127.0.0.1:{self.port}", f"localhost:{self.port}"}
        if self.headers.get("Host") not in hosts:
            return False
        origin = self.headers.get("Origin")
        return origin is None or origin in {f"http://{h}" for h in hosts}

    def log_message(self, fmt, *args):
        pass

    def _send(self, code, body=b"", ctype="application/json", headers=None):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def _json(self, obj, code=200):
        self._send(code, json.dumps(obj).encode())

    def _file(self, base, rel):
        p = (base / rel).resolve()
        if base == self.art and base.resolve() in p.parents and not p.is_file() and p.suffix != ".css" \
                and p.suffix != ".js":                     # a skin folder without its own layout/art
            base, p = HERE / "art", (HERE / "art" / rel).resolve()
        if base.resolve() not in p.parents or not p.is_file():
            empty = {".css": "text/css", ".js": "text/javascript"}.get(p.suffix)
            if empty and base == self.art:                     # missing skin files are simply empty
                return self._send(200, b"", empty)
            return self._send(404, b"not found", "text/plain")
        ctype = {".html": "text/html; charset=utf-8", ".css": "text/css", ".js": "text/javascript",
                 ".png": "image/png", ".svg": "image/svg+xml", ".jpg": "image/jpeg", ".webp": "image/webp",
                 ".woff2": "font/woff2"}.get(p.suffix, "application/octet-stream")
        self._send(200, p.read_bytes(), ctype)

    def _audio(self, query):
        """Chunked s16le mono 48 kHz stream of the speaker (?ch=N: another DSP output), as it leaves the DSP."""
        sp = self.radio.speaker
        if sp is None:
            return self._send(503, b"no sound (emulator off, or --no-sim)", "text/plain")
        ch = int(dict(kv.split("=", 1) for kv in query.split("&") if "=" in kv).get("ch", 0))
        if ch not in (0, 1, 2, 3):
            return self._send(400, b"ch 0-3", "text/plain")
        q = sp.subscribe(ch)
        try:
            self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.send_response(200)
            self.send_header("Content-Type", "audio/L16;rate=48000;channels=1")
            self.send_header("X-Sample-Format", "s16le")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            while self.radio.speaker is sp and sp.alive:
                try:
                    t, pcm = q.get(timeout=1.0)
                except queue.Empty:
                    continue
                parts = [pcm]
                while True:                                # send what has queued up in one chunk
                    try:
                        parts.append(q.get_nowait()[1])
                    except queue.Empty:
                        break
                body = b"".join(parts)
                self.wfile.write(b"%x\r\n%s\r\n" % (len(body), body))
                self.wfile.flush()
            self.wfile.write(b"0\r\n\r\n")
        except OSError:
            pass
        finally:
            sp.unsubscribe(q)
            self.close_connection = True

    def _presence(self):
        """Held open by the page (an EventSource) for --idle-exit; a comment line every 5 s finds a closed page."""
        PRESENCE.enter()
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            while True:
                self.wfile.write(b": alive\n\n")
                self.wfile.flush()
                time.sleep(5)
        except OSError:
            pass
        finally:
            PRESENCE.leave()
            self.close_connection = True

    def _card_export(self):
        card = self.radio.card
        if not card.exists():
            return self._json({"ok": False, "error": "There is no microSD card image yet (start with --make-card, or import one)."}, 404)
        size = card.stat().st_size
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(size))
        self.send_header("Content-Disposition", f'attachment; filename="{RADIOS[RADIO]["model"].lower()}-microsd.img"')
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        with open(card, "rb") as f:                            # QEMU writes through: what the radio wrote is in it
            while True:
                b = f.read(1 << 20)
                if not b:
                    break
                self.wfile.write(b)

    def _card_import(self, n):
        """POST /api/card/import: a raw card image (whole sectors, 55 AA in its first sector, at most 4 GiB) as the
        body; written sparse, padded to 4 GiB (QEMU wants a power-of-2 card), then it replaces the card (the radio,
        if running, is restarted on it). A custom header, as /api/import: a page elsewhere cannot send it."""
        if "X-Card-Image" not in self.headers:
            self.close_connection = True
            return self._send(400, b"X-Card-Image missing", "text/plain")
        err = card_check(n)
        if err:
            self.close_connection = True
            return self._json({"ok": False, "error": err}, 400)
        r = self.radio
        tmp = r.card.with_name(r.card.name + ".import")
        tmp.parent.mkdir(parents=True, exist_ok=True)
        try:
            first = self.rfile.read(min(n, 512))
            if len(first) < 512 or first[510:512] != b"\x55\xaa":
                self.close_connection = True
                return self._json({"ok": False, "error": CARD_NO_SIG}, 400)
            with open(tmp, "wb") as f:
                f.write(first)
                left, zero = n - 512, bytes(1 << 20)
                while left:
                    b = self.rfile.read(min(left, 1 << 20))
                    if not b:
                        raise OSError("the upload ended early")
                    if b == zero[:len(b)]:
                        f.seek(len(b), 1)                      # sparse: zeros are not written
                    else:
                        f.write(b)
                    left -= len(b)
                f.truncate(CARD_SIZE)
            with card_swap(r) as new:
                os.replace(tmp, new)
        except OSError as e:
            tmp.unlink(missing_ok=True)
            return self._json({"ok": False, "error": f"card not imported: {e}"}, 400)
        return self._json({"ok": True, **r.state()})

    def do_GET(self):
        path, _, query = self.path.partition("?")
        r = self.radio
        if not self._local():
            return self._send(403, b"forbidden", "text/plain")
        if path == "/api/audio":
            return self._audio(query)
        if path == "/api/presence":
            return self._presence()
        if path == "/":
            if RADIO != "d74":                                 # the same page, this radio's name and updater
                r = RADIOS[RADIO]
                page = (self.static / "index.html").read_text().replace('data-radio="d74"', f'data-radio="{RADIO}"')
                page = page.replace("TH-D74_V111_e.exe", f"{r['model']}_{r['version'].replace('.', '')}_e.exe")
                page = page.replace("V1.11", r["version"]).replace("TH-D74", r["model"])
                return self._send(200, page.encode(), "text/html; charset=utf-8")
            return self._file(self.static, "index.html")
        if path.startswith("/static/"):
            return self._file(self.static, path[len("/static/"):])
        if path.startswith("/art/"):
            return self._file(self.art, path[len("/art/"):])
        if path == "/api/state":
            return self._json(r.state())
        if path == "/api/card":                                # the microSD card image, for the user to keep
            return self._card_export()
        if path == "/api/frame":                               # raw RGB 240x180; long-polls for a newer one
            since = int(dict(kv.split("=", 1) for kv in query.split("&") if "=" in kv).get("since", -1))
            with r.cond:
                if r.seq == since:
                    r.cond.wait(1.0)
                seq, frame = r.seq, r.frame
            if frame is None or seq == since:
                return self._send(204, headers={"X-Seq": str(seq)})
            return self._send(200, frame, "application/octet-stream", {"X-Seq": str(seq)})
        self._send(404, b"not found", "text/plain")

    def do_POST(self):
        r = self.radio
        n = int(self.headers.get("Content-Length") or 0)
        if self.path == "/api/card/import":                    # streamed: up to 4 GiB
            if not self._local():
                return self._send(403, b"forbidden", "text/plain")
            return self._card_import(n)
        if n > MAX_UPDATER:
            self.close_connection = True
            return self._send(413, b"too large", "text/plain")
        raw = self.rfile.read(n)
        if not self._local():
            return self._send(403, b"forbidden", "text/plain")
        if self.path == "/api/import":                         # the user's own updater, as raw bytes
            # a custom header: a page elsewhere could not send it without a CORS preflight (never answered)
            if "X-Updater-Name" not in self.headers:
                return self._send(400, b"X-Updater-Name missing", "text/plain")
            try:
                IMPORT.start(raw, self.headers["X-Updater-Name"])
            except (RuntimeError, OSError) as e:
                return self._json({"ok": False, "error": str(e)}, 409)
            self.close_connection = True                       # the answer goes out whole, then the work starts
            try:
                self._json({"ok": True, **r.state()})
                self.wfile.flush()
            finally:
                IMPORT.go()
            return
        if self.path == "/api/mic":                            # raw s16le mono 48 kHz
            try:
                return self._json({"ok": True, "taken": r.mic_write(raw)})
            except (RuntimeError, OSError) as e:
                return self._json({"ok": False, "error": str(e)}, 400)
        if self.headers.get("Content-Type", "").split(";")[0].strip() != "application/json":
            return self._send(415, b"application/json only", "text/plain")
        try:
            body = json.loads(raw or b"{}")
            if self.path == "/api/start":
                r.start(body["mode"])
            elif self.path == "/api/stop":
                r.stop()
            elif self.path == "/api/reset":
                r.reset_image(body["mode"])
            elif self.path == "/api/delete":                       # an imported image: its folder and copy
                name = body["mode"]
                if name not in KINDS or self.reload is None:
                    raise ValueError(f"{name!r} is not an imported image")
                if IMPORT.running:
                    raise RuntimeError("an import is running; delete after it")
                ti = thd74_import()
                r.forget_image(name)
                try:
                    ti.delete_image(name, IMPORT.data)
                except ti.Refused as e:
                    raise ValueError(str(e))
                self.reload()
            elif self.path == "/api/card/erase":                   # a blank card in its place
                with card_swap(r) as new:
                    make_card(new)
            elif self.path == "/api/key":
                name, down = body["key"], bool(body["down"])
                if name in ("PTT", "POWER"):
                    r.button(name, down)
                else:
                    r.key(name, down)
            elif self.path == "/api/volume":
                r.volume(body["value"])
            elif self.path == "/api/encoder":
                r.encoder(body["steps"])
            elif self.path == "/api/test" and self.test_hooks:     # emu/panel/panel_test.py only
                if "adc" in body:
                    ch, v = body["adc"]
                    r.hmp(f"qom-set /machine/adc ch{int(ch)} {int(v)}")
                if "audio_in" in body:
                    if not re.fullmatch(r"[\w./-]*", body["audio_in"]):
                        raise ValueError("bad path")
                    r.set_audio_in(body["audio_in"])
                    return self._json({"ok": True, "t": time.time()})   # when the DSP got it
                if body.get("key_held"):                           # the keypad controller's held matrix code
                    out = r.hmp("qom-get /machine/ic730 down")
                    m = re.search(r"^\s*(\d+)\s*$", out or "", re.M)
                    return self._json({"ok": True, "code": int(m[1]) if m else None, "out": out})
                if "hmp_xp" in body:                               # read-only memory peek
                    if not re.fullmatch(r"/\d*[xdu][bhwg] 0x[0-9a-fA-F]+", body["hmp_xp"]):
                        raise ValueError("bad xp")
                    return self._json({"ok": True, "out": r.hmp(f"xp {body['hmp_xp']}")})
            else:
                return self._send(404, b"not found", "text/plain")
        except (KeyError, ValueError, RuntimeError, OSError) as e:
            return self._json({"ok": False, "error": str(e)}, 400)
        self._json({"ok": True, **r.state()})


def default_qemu():
    """The installed Windows layout (qemu/ next to emu/), then the source build."""
    for q in (ROOT / "qemu/qemu-system-arm.exe", ROOT / "qemu-machine/qemu-src/build/qemu-system-arm",
              ROOT / "qemu-machine/qemu-src/build-x86_64-w64-mingw32/qemu-system-arm.exe"):
        if q.is_file():
            return str(q)
    return str(ROOT / "qemu-machine/qemu-src/build/qemu-system-arm")


def default_run(data):
    if WINDOWS:                                                # everything in one folder under %LOCALAPPDATA%
        return str((Path(data) if data else thd74_import().data_dir()) / "run")
    return os.path.expanduser("~/.local/state/thd74-panel")


def find_images(a):
    """{name: path} from --image, else the importer's data folder and emu/build/flash.<name>.bin."""
    images = {}
    for spec in a.image:
        k, v = spec.split("=", 1)
        images[k] = os.path.abspath(v)
    if a.image:
        return images
    KINDS.clear()
    base = Path(a.data) if a.data else thd74_import().data_dir()
    for name, label, path in thd74_import().list_images(base):
        images[name] = path
        LABELS[name] = label
        try:
            KINDS[name] = json.loads((base / "images" / name / "image.json").read_text()).get("mode", "custom")
        except (OSError, ValueError):
            KINDS[name] = "custom"
    for p in sorted((ROOT / "emu/build").glob("flash.*.bin")):
        images.setdefault(p.name[len("flash."):-len(".bin")], str(p))
    order = list(KINDS) + [k for k in LABELS if k not in KINDS]    # the importer's order: stock, frank, custom
    return dict(sorted(images.items(), key=lambda kv: (order.index(kv[0]) if kv[0] in order else 99, kv[0])))


CARD_SIZE = 4 << 30
CARD_NO_SIG = "This is not a card image: its first sector has no partition table or boot sector (no 55 AA signature)."


def card_check(n):
    """The refusals of the web page's card import, for a body of n bytes ('' = fine)."""
    if not n or n % 512:
        return f"This is not a card image: {n} bytes is not a whole number of 512-byte sectors."
    if n > CARD_SIZE:
        return (f"The emulator's microSD card holds 4 GiB; this image is {n / (1 << 30):.1f} GiB. Copy the files you "
                "need onto a 4 GiB image (or the exported card) instead.")
    return ""


@contextlib.contextmanager
def card_swap(radio):
    """Replace the radio's card file: the radio stops, the caller writes the new card to the path it is given, the
    radio starts again with the same image on the new card."""
    was = radio.mode if radio.running() else None
    if was:
        radio.stop()
    new = radio.card.with_name(radio.card.name + ".new")
    new.unlink(missing_ok=True)
    try:
        yield new
        os.replace(new, radio.card)
    finally:
        new.unlink(missing_ok=True)
        if was:
            radio.start(was)


def make_card(path):
    """A blank 4 GiB FAT32 microSD card image (sparse), so the radio boots without the mount-error popup."""
    sys.path.insert(0, str(ROOT / "tools"))
    import sd_image
    sd_image.make_image(Path(path), 4 << 30)
    log(f"made a blank microSD card image {path}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--radio", choices=sorted(RADIOS), default="d74",
                    help="which radio: d74 (TH-D74 V1.11, -M thd74) or d75 (TH-D75 V1.03, -M thd75)")
    ap.add_argument("--port", type=int, default=int(os.environ.get("THD74_PANEL_PORT", 0)) or None)
    ap.add_argument("--qemu", default=os.environ.get("THD74_QEMU") or default_qemu())
    ap.add_argument("--image", action="append", default=[], metavar="NAME=PATH")
    ap.add_argument("--data", help="the importer's data folder (default: $THD74_DATA or the platform default)")
    ap.add_argument("--run", default=os.environ.get("THD74_PANEL_RUN"),
                    help="working copies, card, logs (default ~/.local/state/thd74-panel; Windows: DATA\\run)")
    ap.add_argument("--art", type=Path, default=HERE / "art")
    ap.add_argument("--card", help="microSD card image (raw FAT32, power-of-2 size; default RUN/card.img if it "
                    "exists). One card for all images, like a real card moved between firmwares.")
    ap.add_argument("--make-card", action="store_true", help="create a blank 4 GiB card image at RUN/card.img "
                    "if there is none (the Windows launcher does)")
    ap.add_argument("--no-sim", action="store_true", help="use the DSP stand-in instead of the C674x simulator")
    ap.add_argument("--start", metavar="NAME", help="start this image right away")
    ap.add_argument("--monitor", choices=("unix", "stdio"), default="stdio" if WINDOWS else "unix",
                    help="QEMU monitor transport (default: unix socket; Windows: stdio)")
    ap.add_argument("--audio", choices=("fifo", "tcp"), default="tcp" if WINDOWS else "fifo",
                    help="live audio transport (default: FIFOs; Windows: TCP on 127.0.0.1)")
    ap.add_argument("--no-import", action="store_true", help="no import page (/api/import)")
    ap.add_argument("--idle-exit", type=float, default=0, metavar="SECS",
                    help="exit (stopping QEMU) SECS seconds after the last page closed")
    ap.add_argument("--test-hooks", action="store_true", help="enable /api/test (ADC, audio-in file) for tests")
    ap.add_argument("qemu_args", nargs="*", help="extra QEMU arguments (after --)")
    a = ap.parse_args()
    global RADIO
    RADIO = a.radio
    a.port = a.port or RADIOS[RADIO]["port"]
    own_run = a.run
    a.run = a.run or default_run(a.data)
    if RADIO != "d74":
        # its own run folder (saved settings per image) and its own images: DATA/d75 of the importer's folder
        if not own_run:
            a.run = str(Path(a.run).with_name(Path(a.run).name + "-" + RADIO))
        if not a.data:
            a.data = str(thd74_import().data_dir() / RADIO)
    images = find_images(a)
    if not os.access(a.qemu, os.X_OK):
        sys.exit(f"panel.py: {a.qemu} not found; build it with qemu-machine/setup.sh")
    if not images and (a.no_import or a.image):
        sys.exit("panel.py: no flash image. Import your own updater first: tools/thd74_import.py UPDATER.exe "
                 "(see README), or give --image NAME=PATH")
    radio = Radio(a.qemu, images, a.run, not a.no_sim, a.qemu_args, a.card, a.monitor, a.audio)
    if a.make_card and not radio.card.exists():
        radio.card.parent.mkdir(parents=True, exist_ok=True)
        make_card(radio.card)
    if not a.no_import and not a.image:
        IMPORT.data, IMPORT.qemu = a.data, a.qemu

        def reload():
            with radio.lock:
                radio.images.clear()
                radio.images.update(find_images(a))

        def imported(name):                            # select the new image and start it (a fresh copy)
            reload()
            if name and name in radio.images:
                radio.reset_image(name)
                radio.start(name)
        IMPORT.on_done = imported
        Handler.reload = staticmethod(reload)
    Handler.radio, Handler.art, Handler.port, Handler.test_hooks = radio, a.art, a.port, a.test_hooks
    # Windows: SO_REUSEADDR would let a second server share the port; refuse instead (the launcher probes)
    ThreadingHTTPServer.allow_reuse_address = not WINDOWS
    srv = ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    srv.daemon_threads = True

    def quiet_errors(request, address):                    # a page that closed mid-request is no error
        if not isinstance(sys.exc_info()[1], (ConnectionError, TimeoutError)):
            ThreadingHTTPServer.handle_error(srv, request, address)
    srv.handle_error = quiet_errors

    def bye(*_):
        radio.stop()
        os._exit(0)
    signal.signal(signal.SIGTERM, bye)
    signal.signal(signal.SIGINT, bye)
    if a.idle_exit:
        threading.Thread(target=PRESENCE.watch, args=(radio, a.idle_exit), daemon=True).start()
    if a.start:
        radio.start(a.start)
    log(f"{RADIOS[RADIO]['model']} panel on http://127.0.0.1:{a.port}/ images: {', '.join(images) or '(none yet: import page)'}")
    srv.serve_forever()


if __name__ == "__main__":
    main()
