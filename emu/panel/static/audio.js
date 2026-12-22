// SPDX-License-Identifier: MIT
// TH-D74 panel sound: the radio's speaker in the browser (WebAudio) and the browser's microphone into the
// radio's mic input while PTT is held. Browsers only start audio after a click, so both start from buttons.
//
// Graph:  /api/audio (s16le 48 kHz) -> thd74-player -> gain (mute/volume) -> thd74-tap -> analyser -> speakers
//         microphone -> thd74-mic -> 20 ms blocks -> POST /api/mic (only while PTT is held)
"use strict";
(() => {
  const RATE = 48000;
  const A = {
    ctx: null, player: null, gain: null, tap: null, analyser: null,
    on: false, muted: false, volume: 0.8, stats: {}, streaming: false,
    mic: null, micOn: false, micSent: 0, micQueue: [], micBusy: false,
  };

  async function ensureContext() {
    if (A.ctx) { if (A.ctx.state !== "running") await A.ctx.resume(); return A.ctx; }
    const ctx = new AudioContext({ sampleRate: RATE, latencyHint: "interactive" });
    await ctx.audioWorklet.addModule("/static/audio-worklet.js");
    A.player = new AudioWorkletNode(ctx, "thd74-player", { numberOfInputs: 0, outputChannelCount: [1],
                                                           processorOptions: { prebuffer: 0.06, maxprebuffer: 0.2, headroom: 0.15 } });
    A.gain = ctx.createGain();
    A.tap = new AudioWorkletNode(ctx, "thd74-tap", { outputChannelCount: [1] });
    A.analyser = ctx.createAnalyser();
    A.analyser.fftSize = 2048;
    A.player.connect(A.gain).connect(A.tap).connect(A.analyser).connect(ctx.destination);
    A.player.port.onmessage = (e) => { A.stats = e.data; };
    A.ctx = ctx;
    applyGain();
    if (ctx.state !== "running") await ctx.resume();
    return ctx;
  }

  function applyGain() {
    if (A.gain) A.gain.gain.setTargetAtTime(A.muted ? 0 : A.volume, A.ctx.currentTime, 0.01);
  }

  // One long fetch per stream; it reconnects when the emulator restarts.
  async function stream() {
    while (A.on) {
      try {
        const r = await fetch("/api/audio", { cache: "no-store" });
        if (r.status !== 200 || !r.body) { await sleep(1000); continue; }
        A.streaming = true;
        A.player.port.postMessage("reset");
        const rd = r.body.getReader();
        let carry = null;
        while (A.on) {
          const { value, done } = await rd.read();
          if (done) break;
          let bytes = value;
          if (carry) { bytes = new Uint8Array(carry.length + value.length); bytes.set(carry); bytes.set(value, carry.length); carry = null; }
          const even = bytes.length & ~1;
          if (even < bytes.length) carry = bytes.slice(even);
          if (even) {
            const buf = bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + even);
            A.player.port.postMessage(buf, [buf]);
          }
        }
        rd.cancel().catch(() => {});
      } catch (e) { /* server restarting */ }
      A.streaming = false;
      await sleep(500);
    }
  }
  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

  async function soundOn() {
    await ensureContext();
    if (!A.on) { A.on = true; stream(); }
    ui();
  }
  function soundOff() { A.on = false; ui(); }

  // ------------------------------------------------------------------ microphone
  async function micOn() {
    await ensureContext();
    if (!A.mic) {
      const media = await navigator.mediaDevices.getUserMedia({ audio: {
        channelCount: 1, sampleRate: RATE, echoCancellation: false, noiseSuppression: false, autoGainControl: false } });
      const src = A.ctx.createMediaStreamSource(media);
      const node = new AudioWorkletNode(A.ctx, "thd74-mic", { numberOfOutputs: 0 });
      src.connect(node);
      node.port.onmessage = (e) => { if (window.thd74 && window.thd74.state().ptt_local) queueMic(e.data); };
      A.mic = { media, src, node };
    }
    A.micOn = true;
    ui();
  }
  function micOff() {
    if (A.mic) {
      for (const t of A.mic.media.getTracks()) t.stop();
      A.mic.src.disconnect(); A.mic.node.disconnect();
      A.mic = null;
    }
    A.micOn = false;
    ui();
  }
  // Blocks go one request at a time, in order; a backlog is merged so latency stays low.
  function queueMic(buf) {
    if (!A.micOn) return;
    A.micQueue.push(buf);
    if (A.micQueue.length > 10) A.micQueue.splice(0, A.micQueue.length - 10);
    if (!A.micBusy) sendMic();
  }
  async function sendMic() {
    A.micBusy = true;
    while (A.micQueue.length) {
      const parts = A.micQueue.splice(0);
      const len = parts.reduce((n, b) => n + b.byteLength, 0), body = new Uint8Array(len);
      let o = 0;
      for (const b of parts) { body.set(new Uint8Array(b), o); o += b.byteLength; }
      try {
        await fetch("/api/mic", { method: "POST", headers: { "Content-Type": "application/octet-stream" }, body });
        A.micSent += len / 2;
      } catch (e) { break; }
    }
    A.micBusy = false;
  }

  // ------------------------------------------------------------------ UI (toolbar controls)
  const $ = (id) => document.getElementById(id);
  function ui() {
    const s = $("sound"), m = $("mute"), mic = $("mic");
    if (s) { s.textContent = A.on ? "Sound on" : "Sound"; s.classList.toggle("on", A.on); }
    if (m) { m.textContent = A.muted ? "Unmute" : "Mute"; m.disabled = !A.on; m.classList.toggle("on", A.muted); }
    if (mic) { mic.textContent = A.micOn ? "Mic on" : "Mic"; mic.classList.toggle("on", A.micOn); }
  }
  function meter() {
    const el = $("level");
    if (el && A.analyser && A.on) {
      const x = new Float32Array(A.analyser.fftSize);
      A.analyser.getFloatTimeDomainData(x);
      let p = 0;
      for (const v of x) p = Math.max(p, Math.abs(v));
      el.style.setProperty("--level", Math.min(1, p).toFixed(3));
      const sp = window.thd74 ? window.thd74.state().audio : null;
      el.title = `buffer ${((A.stats.fill || 0) * 1000).toFixed(0)} ms, underruns ${A.stats.underruns || 0}` +
        (sp && sp.rate ? `, emulator audio at ${(sp.rate / RATE).toFixed(2)}x real time` : "");
    }
    requestAnimationFrame(meter);
  }
  function bind() {
    $("sound")?.addEventListener("click", () => (A.on ? soundOff() : soundOn()));
    $("mute")?.addEventListener("click", () => { A.muted = !A.muted; applyGain(); ui(); });
    $("gain")?.addEventListener("input", (e) => { A.volume = +e.target.value; applyGain(); });
    $("mic")?.addEventListener("click", () => (A.micOn ? micOff() : micOn().catch((e) => {
      alert(`Microphone not available: ${e.message}`); micOff(); })));
    ui();
    meter();
  }

  // For tests and skins: record what reaches the tap (after mute/volume), and latency figures.
  function record(seconds) {
    return new Promise((resolve) => {
      A.tap.port.onmessage = (e) => {
        const ts = A.ctx.getOutputTimestamp();
        // context time -> epoch ms, via the output timestamp pair
        const epoch0 = performance.timeOrigin + ts.performanceTime + (e.data.t0 - ts.contextTime) * 1000;
        resolve({ samples: e.data.samples, t0_epoch_ms: epoch0, rate: A.ctx.sampleRate });
      };
      A.tap.port.postMessage("start");
      setTimeout(() => A.tap.port.postMessage("stop"), seconds * 1000);
    });
  }
  function latency() {
    const c = A.ctx;
    return { buffer_ms: (A.stats.fill || 0) * 1000, base_ms: c ? c.baseLatency * 1000 : 0,
             output_ms: c && c.outputLatency ? c.outputLatency * 1000 : 0, stats: A.stats };
  }

  window.thd74audio = { soundOn, soundOff, micOn, micOff, record, latency, state: () => A };
  if (document.readyState === "loading") document.addEventListener("DOMContentLoaded", bind); else bind();
})();
