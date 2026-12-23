#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Headless-Chromium test of the front panel: art, keys, PTT, sound out (WebAudio), microphone in.

    emu/panel/panel_test.py --image stock=PATH/flash.bin [--qemu PATH] [--port 6175] [--card CARD.img]
                            [--shots DIR] [--chromium /usr/bin/chromium] [--panel-arg=--audio=tcp ...]

Starts its own panel.py (--test-hooks) and QEMU in a temporary run directory, drives the page in Chromium
(Playwright) and checks:
  * the art and layout load, every key and the volume knob are on the page;
  * MENU (click) and Esc (keyboard) change the LCD; PTT held puts the radio in TX;
  * sound: after a click on Sound, a test tone fed to band A's FM detector (DSP audio-in) with the squelch
    opened (ADC CH6) is recorded from the page's WebAudio graph (a tap after the volume/mute gain) and
    correlated with the tone (pass: r > 0.9); the end-to-end latency (tone into the DSP -> sample in the
    graph) is measured (pass: < 300 ms); squelch closed -> exact silence; volume knob 64 -> quieter; Mute ->
    silence;
  * microphone: with Chromium's fake capture device playing a test tone, Mic + PTT held puts the tone on the
    DSP's transmit modulation output (audio-out channel 1, GET /api/audio?ch=1), r > 0.9; PTT without Mic
    leaves it silent;
  * no request leaves 127.0.0.1.
Needs: numpy, playwright (Python) and a Chromium. Exit 0 = all passed. Prints one line per check.
"""
import argparse
import base64
import http.client
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import wave
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FS = 48000
results = []


def check(name, ok, detail=""):
    results.append((name, bool(ok)))
    print(f"{'PASS' if ok else 'FAIL'}  {name}  {detail}", flush=True)


def melody(seconds, amp=0.25):
    """Tones 700/1000/1300/1600 Hz, 150 ms each, phase-continuous and gapless (s16 array). Gapless, so a run
    of exact zeros in a recording can only be a gap in playback, never part of the signal."""
    n = int(seconds * FS)
    f = np.array((700, 1000, 1300, 1600))[(np.arange(n) // int(.15 * FS)) % 4]
    return (amp * np.sin(2 * np.pi * np.cumsum(f) / FS) * 32767).astype("<i2")


def first_order(x, b1, b0, a1, a0):
    """Analogue (b1 s + b0) / (a1 s + a0) by the bilinear transform at FS."""
    K = 2 * FS
    B0, B1, A0, A1 = b1 * K + b0, b0 - b1 * K, a1 * K + a0, a0 - a1 * K
    y, xp, yp = np.empty(len(x)), 0.0, 0.0
    for i, v in enumerate(x.tolist()):
        yp = (B0 * v + B1 * xp - A1 * yp) / A0
        xp = v
        y[i] = yp
    return y


TAU = 750e-6                                              # the standard NBFM emphasis time constant


def deemphasis(x):
    return first_order(x, 0, 1, TAU, 1)


def preemphasis(x):
    return first_order(x, TAU, 1, 1 / (2 * np.pi * 20000), 1)     # zero at 212 Hz, pole far above the band


def runs(x, gap=32, least=0.25):
    """(start, end) of the stretches of x without gap or more exact zeros, at least `least` seconds long."""
    z = np.concatenate(([0], (x == 0).astype(int), [0]))
    zs, ze = np.flatnonzero(np.diff(z) == 1), np.flatnonzero(np.diff(z) == -1)
    cuts = [(a, b) for a, b in zip(zs, ze) if b - a >= gap]
    out, pos = [], 0
    for a, b in cuts + [(len(x), len(x))]:
        if a - pos >= least * FS:
            out.append((pos, a))
        pos = b
    return out


def run_r(x, ref):
    """Correlation per played run (edges trimmed), weighted by length; fraction of time with sound."""
    rs, total = [], 0
    for a, b in runs(x):
        seg = x[a + 480:b - 480]
        if len(seg) > FS // 10:
            r, _ = best_r(seg, ref)
            rs.append((r, len(seg)))
            total += len(seg)
    if not rs:
        return 0.0, 0, 0.0
    return sum(r * n for r, n in rs) / total, len(rs), total


def window_r(x, ref, win=0.04):
    """Median correlation of 40 ms windows of x, each at its best place in ref (survives dropped blocks)."""
    n = int(win * FS)
    return float(np.median([best_r(x[i:i + n], ref)[0] for i in range(0, len(x) - n, n)]))


def best_r(got, ref):
    """Correlation coefficient of got with the best-matching stretch of ref (FFT cross-correlation)."""
    n, L = len(got), len(ref)
    c = np.fft.irfft(np.fft.rfft(ref - ref.mean(), 2 * L) * np.conj(np.fft.rfft(got - got.mean(), 2 * L)), 2 * L)
    k = int(np.argmax(c[:L - n]))
    return float(np.corrcoef(ref[k:k + n], got)[0, 1]), k


class Panel:
    def __init__(self, port):
        self.port = port

    def req(self, method, path, body=None, ctype="application/json"):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=30)
        data = body if isinstance(body, (bytes, type(None))) else json.dumps(body).encode()
        c.request(method, path, data, {"Content-Type": ctype} if data is not None else {})
        r = c.getresponse()
        d = r.read()
        c.close()
        return json.loads(d) if r.headers.get("Content-Type", "").startswith("application/json") else d

    def state(self):
        return self.req("GET", "/api/state")

    def test(self, **kw):
        return self.req("POST", "/api/test", kw)

    def grab(self, ch, seconds, out):
        """Read the raw stream of DSP output channel ch for some seconds (a thread)."""
        def run():
            c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
            c.request("GET", f"/api/audio?ch={ch}")
            r = c.getresponse()
            buf, t0 = b"", time.time()
            while time.time() - t0 < seconds:
                buf += r.read1(65536)
            c.close()
            out.append(np.frombuffer(buf[:len(buf) // 2 * 2], dtype="<i2").astype(float) / 32768)
        th = threading.Thread(target=run)
        th.start()
        return th


def record(page, seconds):
    """Samples that reached the page's WebAudio tap, and the epoch time (ms) of the first one."""
    r = page.evaluate("""async (s) => {
        const r = await window.thd74audio.record(s);
        const u8 = new Uint8Array(r.samples.buffer);
        let bin = ""; for (let i = 0; i < u8.length; i += 0x8000) bin += String.fromCharCode(...u8.subarray(i, i + 0x8000));
        return { b64: btoa(bin), t0: r.t0_epoch_ms, rate: r.rate, lat: window.thd74audio.latency() };
    }""", seconds)
    x = np.frombuffer(base64.b64decode(r["b64"]), dtype="<f4").astype(float)
    return x, r["t0"], r["lat"]


def lcd_hash(page):
    return page.evaluate("""() => { const c = document.getElementById('lcd');
        const d = c.getContext('2d').getImageData(0, 0, 240, 180).data; let h = 0;
        for (let i = 0; i < d.length; i += 7) h = (h * 31 + d[i]) | 0; return h; }""")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", required=True, metavar="NAME=PATH")
    ap.add_argument("--qemu", default=os.environ.get("THD74_QEMU",
                                                     str(ROOT / "qemu-machine/qemu-src/build/qemu-system-arm")))
    ap.add_argument("--port", type=int, default=6175)
    ap.add_argument("--card", help="microSD card image (copied); without one the boot stops at a mount error")
    ap.add_argument("--shots", help="save screenshots here")
    ap.add_argument("--chromium", default=shutil.which("chromium") or "/usr/bin/chromium")
    ap.add_argument("--keep", action="store_true", help="keep the temporary directory")
    ap.add_argument("--panel-arg", action="append", default=[], metavar="ARG",
                    help="extra panel.py argument, e.g. --panel-arg=--audio=tcp --panel-arg=--monitor=stdio "
                         "(the Windows transports)")
    a = ap.parse_args()
    from playwright.sync_api import sync_playwright

    # A short directory: QEMU's monitor socket path must stay under 108 bytes.
    tmp = Path(tempfile.mkdtemp(prefix="thd74pt-", dir="/tmp"))
    name, img = a.image.split("=", 1)
    if a.card:
        shutil.copyfile(a.card, tmp / "card.img")
    rx = melody(6)
    rx.tofile(tmp / "rx.s16")
    with wave.open(str(tmp / "mic.wav"), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(FS)
        w.writeframes(melody(4, 0.05).tobytes())       # a speaking level: louder hits the TX limiter
    log = open(tmp / "panel.log", "w")
    srv = subprocess.Popen([sys.executable, str(HERE / "panel.py"), "--port", str(a.port), "--qemu", a.qemu,
                            "--image", f"{name}={img}", "--run", str(tmp), "--test-hooks", "--start", name] + a.panel_arg,
                           stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    P = Panel(a.port)
    shots = Path(a.shots) if a.shots else None
    if shots:
        shots.mkdir(parents=True, exist_ok=True)
    try:
        t0 = time.time()
        st = {}
        while time.time() - t0 < 300:
            try:
                st = P.state()
                if st["phase"] == "ready" and st["audio"]["streaming"]:
                    break
            except OSError:
                pass
            time.sleep(1)
        check("boot to main screen, speaker stream attached", st.get("phase") == "ready",
              f"{time.time() - t0:.0f} s")
        if st.get("phase") != "ready":
            return 1
        with sync_playwright() as pw:
            br = pw.chromium.launch(executable_path=a.chromium, args=[
                "--no-sandbox", "--use-fake-ui-for-media-stream", "--use-fake-device-for-media-stream",
                f"--use-file-for-fake-audio-capture={tmp / 'mic.wav'}"])
            ctx = br.new_context(viewport={"width": 900, "height": 1300})
            page = ctx.new_page()
            urls, errors = [], []
            page.on("request", lambda r: urls.append(r.url))
            page.on("pageerror", lambda e: errors.append(str(e)))
            base = f"http://127.0.0.1:{a.port}/"
            page.goto(base)
            page.wait_for_function("() => document.querySelector('.skin')?.dataset.art === 'loaded'", timeout=10000)
            nat = page.evaluate("() => document.querySelector('.skin > .art').naturalWidth")
            nkeys = page.locator("[data-key]").count()
            check("art loads, keys and knob placed", nat > 0 and nkeys == 24 and page.locator("#knob").count() == 1,
                  f"art {nat} px wide, {nkeys} keys")
            page.wait_for_function("() => +document.getElementById('lcd').dataset.seq > 0", timeout=10000)
            page.wait_for_timeout(1500)
            if shots:
                page.screenshot(path=str(shots / "panel_main.png"))

            # keys
            h0 = lcd_hash(page)
            page.locator('[data-key="MENU"]').click()
            page.wait_for_timeout(2500)
            h1 = lcd_hash(page)
            if shots:
                page.screenshot(path=str(shots / "panel_menu.png"))
            page.keyboard.press("Escape")
            page.wait_for_timeout(2500)
            h2 = lcd_hash(page)
            check("MENU click and Esc key change the LCD", h1 != h0 and h2 != h1)

            # PTT without the microphone: TX, and the modulation channel stays silent
            tx = []
            th = P.grab(1, 3.5, tx)
            ptt = page.locator('[data-key="PTT"]').bounding_box()
            page.mouse.move(ptt["x"] + ptt["width"] / 2, ptt["y"] + ptt["height"] / 2)
            page.mouse.down()
            page.wait_for_timeout(1500)
            s_tx = P.state()
            status = page.locator("#status").inner_text()
            if shots:
                page.screenshot(path=str(shots / "panel_tx.png"))
            page.wait_for_timeout(1000)
            page.mouse.up()
            th.join()
            page.wait_for_timeout(1500)
            check("PTT held -> TX", s_tx["ptt"] and "TX" in status and not P.state()["ptt"], status)
            check("PTT without Mic: transmit modulation silent", np.abs(tx[0]).max() == 0 if len(tx[0]) else False,
                  f"{len(tx[0]) / FS:.1f} s, peak {np.abs(tx[0]).max() if len(tx[0]) else -1:.5f}")

            # sound: click, open squelch, tone in, record from the graph
            page.locator("#sound").click()
            page.wait_for_function("() => window.thd74audio.state().streaming", timeout=10000)
            P.test(adc=[6, 0x20])                         # band A noise low: squelch opens
            page.wait_for_timeout(2500)
            box = {}
            def feed():
                time.sleep(0.8)
                box["t"] = P.test(audio_in=str(tmp / "rx.s16"))["t"]
            th = threading.Thread(target=feed)
            th.start()
            x, t0_ms, lat = record(page, 5.0)
            th.join()
            if shots:
                page.screenshot(path=str(shots / "panel_sound.png"))
            speed = P.state()["audio"]["rate"] / FS
            np.save(tmp / "browser_rx.npy", x)
            on = np.flatnonzero(np.abs(x) > 0.02)
            ok = len(on) > 0
            if ok:
                onset_ms = t0_ms + on[0] * 1000 / FS
                e2e = onset_ms - box["t"] * 1000
                ref = rx.astype(float) / 32768
                tail = x[on[0]:]
                r_raw = run_r(tail, ref)[0]
                r, nruns, played = run_r(tail, deemphasis(ref))
                seg = tail[:int(0.5 * FS)]
                rms128 = np.std(seg[seg != 0])
            check("sound: tone heard in the browser, correlation r > 0.9", ok and r > 0.9,
                  f"r = {r:.4f} vs the tone through 750 us de-emphasis ({r_raw:.4f} vs the raw tone), over "
                  f"{nruns} played run(s), sound {played / max(1, len(tail)):.0%} of the time; "
                  f"DSP audio at {speed:.2f}x real time" if ok else "silent")
            check("sound: latency < 300 ms", ok and e2e + lat["output_ms"] < 300,
                  f"end-to-end (DSP input -> WebAudio graph) {e2e:.0f} ms + output {lat['output_ms']:.0f} ms; "
                  f"page jitter buffer {lat['buffer_ms']:.0f} ms, base {lat['base_ms']:.0f} ms, "
                  f"prebuffer {lat['stats'].get('prebuffer', 0) * 1000:.0f} ms, underruns "
                  f"{lat['stats'].get('underruns')}" if ok else "")

            # radio volume knob: 64 is quieter than 128 (the DSP applies it)
            page.evaluate("() => window.thd74.setVol(64)")
            page.wait_for_timeout(800)
            P.test(audio_in=str(tmp / "rx.s16"))
            page.wait_for_timeout(300)
            x64, _, _ = record(page, 2.0)
            page.evaluate("() => window.thd74.setVol(128)")
            x64 = x64[int(0.5 * FS):]
            d64 = 20 * np.log10(max(np.std(x64[x64 != 0]) if np.any(x64) else 0, 1e-9) / max(rms128, 1e-9))
            check("sound: volume knob 64 is quieter than 128", d64 < -6, f"{d64:+.1f} dB")

            # page mute
            page.locator("#mute").click()
            page.wait_for_timeout(300)
            P.test(audio_in=str(tmp / "rx.s16"))
            xm, _, _ = record(page, 1.5)
            page.locator("#mute").click()
            check("sound: Mute silences the page", np.abs(xm[int(0.1 * FS):]).max() < 1e-4,
                  f"peak {np.abs(xm[int(0.1 * FS):]).max():.6f}")

            # squelch closed: the radio shuts its speaker gate -> exact silence
            P.test(adc=[6, 0x60])
            page.wait_for_timeout(2500)
            P.test(audio_in=str(tmp / "rx.s16"))
            xs, _, _ = record(page, 3.0)
            check("sound: squelch closed -> silence", len(xs) > FS and np.abs(xs).max() == 0,
                  f"{len(xs) / FS:.1f} s, peak {np.abs(xs).max():.6f}")
            P.test(audio_in="")

            # microphone: fake capture device plays mic.wav; Mic + PTT -> transmit modulation
            page.locator("#mic").click()
            page.wait_for_function("() => window.thd74audio.state().micOn", timeout=10000)
            tx = []
            th = P.grab(1, 5.0, tx)
            time.sleep(0.3)
            page.mouse.move(ptt["x"] + ptt["width"] / 2, ptt["y"] + ptt["height"] / 2)
            page.mouse.down()
            page.wait_for_timeout(3500)
            page.mouse.up()
            th.join()
            m = tx[0]
            np.save(tmp / "dsp_tx.npy", m)
            act = np.flatnonzero(np.abs(m) > 0.003)
            ok = len(act) > FS // 2
            if ok:
                seg = m[act[0] + int(0.2 * FS): act[-1]]
                ref = np.frombuffer(wave.open(str(tmp / "mic.wav")).readframes(10 ** 7), "<i2").astype(float)
                ref = np.tile(ref, 3)
                r_m_raw = window_r(seg, ref)
                r_m = window_r(seg, preemphasis(ref))
            st = P.state()
            check("mic: browser microphone reaches the DSP transmit path, r > 0.9", ok and r_m > 0.9,
                  f"median r = {r_m:.4f} vs the tone through 750 us pre-emphasis ({r_m_raw:.4f} raw; 40 ms "
                  f"windows), {len(act) / FS:.1f} s active, "
                  f"{st['audio']['mic_samples']} mic samples taken" if ok else "transmit modulation silent")
            page.locator("#mic").click()

            foreign = [u for u in urls if not u.startswith(base) and not u.startswith("data:")]
            check("no request leaves 127.0.0.1", not foreign, f"{len(urls)} requests" +
                  (f", foreign: {foreign[:3]}" if foreign else ""))
            check("no page errors", not errors, "; ".join(errors[:3]))
            br.close()
    finally:
        try:
            P.req("POST", "/api/stop", {})
        except OSError:
            pass
        srv.send_signal(signal.SIGTERM)                    # panel.py stops its own QEMU by PID
        try:
            srv.wait(15)
        except subprocess.TimeoutExpired:
            srv.kill()
        if not a.keep:
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("kept", tmp)
    bad = [n for n, ok in results if not ok]
    print(f"{len(results) - len(bad)}/{len(results)} passed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
