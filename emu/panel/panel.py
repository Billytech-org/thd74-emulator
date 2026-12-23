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

Security: binds to 127.0.0.1; requests whose Host is not 127.0.0.1/localhost:PORT, or whose Origin is another
site, are refused (a web page elsewhere must not drive the radio). --test-hooks adds /api/test (ADC and
audio-in file), for emu/panel/panel_test.py only.
"""
import array
import fcntl
import queue
import select
import argparse
import hashlib
import json
import os
import re
import signal
import socket
import subprocess
import sys
import threading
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
# LCD grab period. Not faster than 0.2 s: HMP commands at 30-50 ms intervals were seen to end in a firmware
# watchdog reset about a minute later (each command pauses the machine briefly).
GRAB_PERIOD = 0.2
RATE = 48000                                               # McASP frame rate of the DSP's audio
F_SETPIPE_SZ = 1031


class SpeakerStream:
    """Reads the DSP's audio-out FIFO (s32le frames of 4 channels) and fans one channel out as s16le mono:
    0 = speaker (the default), 1 = transmit modulation, 2 = Bluetooth headset (emu/audio_out.py names)."""

    def __init__(self, fifo):
        self.fifo = Path(fifo)
        self.fifo.unlink(missing_ok=True)
        os.mkfifo(self.fifo, 0o600)
        # Reader first and non-blocking: QEMU opens its end with O_NONBLOCK, which needs a reader.
        self.fd = os.open(self.fifo, os.O_RDONLY | os.O_NONBLOCK)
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

    def _run(self):
        carry = b""
        while self.alive:
            try:
                r, _, _ = select.select([self.fd], [], [], 0.5)
                if not r:
                    continue
                data = os.read(self.fd, 65536)
            except OSError:
                break
            if not data:                                   # writer closed (QEMU stopped or audio-out reset)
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
        try:
            os.close(self.fd)
        except OSError:
            pass
        self.fifo.unlink(missing_ok=True)


class MicStream:
    """The browser's microphone into the DSP's mic input: a FIFO that QEMU reads as data arrives."""

    def __init__(self, fifo):
        self.fifo = Path(fifo)
        self.fifo.unlink(missing_ok=True)
        os.mkfifo(self.fifo, 0o600)
        # Read-write keeps the FIFO open without a peer; it also lets us drain what the DSP has not taken.
        self.fd = os.open(self.fifo, os.O_RDWR | os.O_NONBLOCK)
        try:
            fcntl.fcntl(self.fd, F_SETPIPE_SZ, 16384)       # at most ~170 ms queued in the pipe
        except OSError:
            pass
        self.samples = self.dropped = 0

    def write(self, pcm):
        try:
            n = os.write(self.fd, pcm[:len(pcm) // 2 * 2])
            self.samples += n // 2
            self.dropped += (len(pcm) - n) // 2
        except BlockingIOError:                            # the DSP is behind: drop, keep latency bounded
            self.dropped += len(pcm) // 2

    def drain(self):
        try:
            while os.read(self.fd, 65536):
                pass
        except BlockingIOError:
            pass

    def close(self):
        try:
            os.close(self.fd)
        except OSError:
            pass
        self.fifo.unlink(missing_ok=True)


def log(*a):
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


class Radio:
    """The one emulated radio this server drives."""

    def __init__(self, qemu, images, run, sim, extra, card=None):
        self.qemu, self.images, self.run, self.sim, self.extra = qemu, images, Path(run), sim, extra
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
            sock.unlink(missing_ok=True)
            cmd = [self.qemu, "-M", "thd74", "-drive", f"if=pflash,format=raw,file={flash}",
                   "-display", "none", "-serial", "null", "-no-reboot",
                   "-monitor", f"unix:{sock},server=on,wait=off"]
            self._close_audio()
            if self.sim:
                cmd += ["-global", "thd74-dsp.sim=on", "-global", "thd74-dsp.audio-out-gate=on"]
                self.speaker = SpeakerStream(d / "speaker.fifo")
                self.mic = MicStream(d / "mic.fifo")
            self.audio_attached, self.ain = False, ""
            if self.card.exists():                             # without a card the radio shows a mount error
                cmd += ["-drive", f"if=sd,format=raw,file={self.card}"]
            cmd += self.extra
            logf = open(d / "qemu.log", "w")
            self.proc = subprocess.Popen(cmd, cwd=d, stdin=subprocess.DEVNULL, stdout=logf,
                                         stderr=subprocess.STDOUT, start_new_session=True)
            (d / "qemu.pid").write_text(str(self.proc.pid))
            self.mode = mode                                   # the grabber reads it if QEMU exits at once
            log(f"started {mode} qemu pid {self.proc.pid}")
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
                os.kill(p.pid, signal.SIGKILL)                 # our own QEMU only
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
            out = self.hmp(f"qom-set /machine/dsp audio-out {self.speaker.fifo}")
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
        self.set_audio_in(str(self.mic.fifo))
        self.mic.write(pcm)
        return True

    def reset_image(self, mode):
        with self.lock:
            if self.running() and self.mode == mode:
                self.stop()
            flash = self.run / mode / "flash.bin"
            flash.unlink(missing_ok=True)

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

    def volume(self, value):
        self.hmp(f"qom-set /machine/adc ch3 {max(0, min(255, int(value)))}")

    # ------------------------------------------------------------------ screen
    def _grab(self):
        d = self.run / self.mode
        ppm = d / "lcd.ppm"
        ppm.unlink(missing_ok=True)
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
                "images": [{"name": n, "label": LABELS.get(n, n)} for n in self.images]}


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

    def do_GET(self):
        path, _, query = self.path.partition("?")
        r = self.radio
        if not self._local():
            return self._send(403, b"forbidden", "text/plain")
        if path == "/api/audio":
            return self._audio(query)
        if path == "/":
            return self._file(self.static, "index.html")
        if path.startswith("/static/"):
            return self._file(self.static, path[len("/static/"):])
        if path.startswith("/art/"):
            return self._file(self.art, path[len("/art/"):])
        if path == "/api/state":
            return self._json(r.state())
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
        raw = self.rfile.read(n)
        if not self._local():
            return self._send(403, b"forbidden", "text/plain")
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
            elif self.path == "/api/key":
                name, down = body["key"], bool(body["down"])
                if name in ("PTT", "POWER"):
                    r.button(name, down)
                else:
                    r.key(name, down)
            elif self.path == "/api/volume":
                r.volume(body["value"])
            elif self.path == "/api/test" and self.test_hooks:     # emu/panel/panel_test.py only
                if "adc" in body:
                    ch, v = body["adc"]
                    r.hmp(f"qom-set /machine/adc ch{int(ch)} {int(v)}")
                if "audio_in" in body:
                    if not re.fullmatch(r"[\w./-]*", body["audio_in"]):
                        raise ValueError("bad path")
                    r.set_audio_in(body["audio_in"])
                    return self._json({"ok": True, "t": time.time()})   # when the DSP got it
                if "hmp_xp" in body:                               # read-only memory peek
                    if not re.fullmatch(r"/\d*[xdu][bhwg] 0x[0-9a-fA-F]+", body["hmp_xp"]):
                        raise ValueError("bad xp")
                    return self._json({"ok": True, "out": r.hmp(f"xp {body['hmp_xp']}")})
            else:
                return self._send(404, b"not found", "text/plain")
        except (KeyError, ValueError, RuntimeError, OSError) as e:
            return self._json({"ok": False, "error": str(e)}, 400)
        self._json({"ok": True, **r.state()})


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=int(os.environ.get("THD74_PANEL_PORT", 6074)))
    ap.add_argument("--qemu", default=os.environ.get("THD74_QEMU",
                                                     str(ROOT / "qemu-machine/qemu-src/build/qemu-system-arm")))
    ap.add_argument("--image", action="append", default=[], metavar="NAME=PATH")
    ap.add_argument("--data", help="the importer's data folder (default: $THD74_DATA or the platform default)")
    ap.add_argument("--run", default=os.environ.get("THD74_PANEL_RUN",
                                                    os.path.expanduser("~/.local/state/thd74-panel")))
    ap.add_argument("--art", type=Path, default=HERE / "art")
    ap.add_argument("--card", help="microSD card image (raw FAT32, power-of-2 size; default RUN/card.img if it "
                    "exists). One card for all images, like a real card moved between firmwares.")
    ap.add_argument("--no-sim", action="store_true", help="use the DSP stand-in instead of the C674x simulator")
    ap.add_argument("--start", metavar="NAME", help="start this image right away")
    ap.add_argument("--test-hooks", action="store_true", help="enable /api/test (ADC, audio-in file) for tests")
    ap.add_argument("qemu_args", nargs="*", help="extra QEMU arguments (after --)")
    a = ap.parse_args()
    images = {}
    for spec in a.image:
        k, v = spec.split("=", 1)
        images[k] = os.path.abspath(v)
    if not images:
        sys.path.insert(0, str(ROOT / "tools"))
        import thd74_import
        for name, label, path in thd74_import.list_images(a.data):
            images[name] = path
            LABELS[name] = label
        for p in sorted((ROOT / "emu/build").glob("flash.*.bin")):
            images.setdefault(p.name[len("flash."):-len(".bin")], str(p))
        order = list(LABELS)
        images = dict(sorted(images.items(), key=lambda kv: (order.index(kv[0]) if kv[0] in order else 99, kv[0])))
    if not images:
        sys.exit("panel.py: no flash image. Import your own updater first: tools/thd74_import.py UPDATER.exe "
                 "(see README), or give --image NAME=PATH")
    if not os.access(a.qemu, os.X_OK):
        sys.exit(f"panel.py: {a.qemu} not found; build it with qemu-machine/setup.sh")
    radio = Radio(a.qemu, images, a.run, not a.no_sim, a.qemu_args, a.card)
    Handler.radio, Handler.art, Handler.port, Handler.test_hooks = radio, a.art, a.port, a.test_hooks
    srv = ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    srv.daemon_threads = True

    def bye(*_):
        radio.stop()
        os._exit(0)
    signal.signal(signal.SIGTERM, bye)
    signal.signal(signal.SIGINT, bye)
    if a.start:
        radio.start(a.start)
    log(f"TH-D74 panel on http://127.0.0.1:{a.port}/ images: {', '.join(images)}")
    srv.serve_forever()


if __name__ == "__main__":
    main()
