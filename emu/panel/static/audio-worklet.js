// SPDX-License-Identifier: MIT
// AudioWorklet processors of the TH-D74 panel (loaded by static/audio.js).
//
//   thd74-player  plays the speaker stream (s16le mono 48 kHz from /api/audio) out of a jitter buffer.
//                 It plays the samples exactly as the DSP made them. It starts after the prebuffer, drops the
//                 oldest audio when more than prebuffer + headroom is queued (latency stays bounded), and
//                 rebuffers when it runs dry. That happens when the DSP simulator runs slower than real time
//                 on this computer: each underrun raises the prebuffer (60 ms up to 200 ms: fewer, longer
//                 gaps instead of crackle); after 10 s without one it steps back down.
//   thd74-tap     passes audio through and, on request, records what reaches it (tests, level checks).
//   thd74-mic     cuts the microphone into 20 ms s16le blocks for /api/mic.
"use strict";

class Player extends AudioWorkletProcessor {
  constructor(opts) {
    super();
    const o = (opts && opts.processorOptions) || {};
    this.buf = new Float32Array(sampleRate * 4);
    this.w = 0;                    // samples written (absolute)
    this.r = 0;                    // samples played or skipped (absolute)
    this.minTarget = Math.round((o.prebuffer || 0.06) * sampleRate);
    this.maxTarget = Math.round((o.maxprebuffer || 0.2) * sampleRate);
    this.headroom = Math.round((o.headroom || 0.15) * sampleRate);
    this.target = this.minTarget;
    this.max = this.target + this.headroom;
    this.calm = 0;                 // seconds since the last underrun
    this.buffering = true;
    this.stats = { underruns: 0, dropped: 0, received: 0, played: 0 };
    this.next = 0;
    this.port.onmessage = (e) => {
      const d = e.data;
      if (d === "reset") { this.w = 0; this.r = 0; this.buffering = true; return; }
      const s = new Int16Array(d), n = this.buf.length;
      for (let i = 0; i < s.length; i++) this.buf[(this.w + i) % n] = s[i] / 32768;
      this.w += s.length;
      this.stats.received += s.length;
      if (this.w - this.r > this.max) {                    // too far behind: skip to the target depth
        const skip = this.w - this.target - this.r;
        this.stats.dropped += Math.floor(skip);
        this.r += skip;
      }
    };
  }

  setTarget(t) {
    this.target = Math.round(Math.min(this.maxTarget, Math.max(this.minTarget, t)));
    this.max = this.target + this.headroom;
  }

  process(inputs, outputs) {
    const out = outputs[0][0], n = this.buf.length;
    const fill = this.w - this.r;
    if (this.buffering && fill >= this.target) this.buffering = false;
    if (this.buffering) {
      out.fill(0);
    } else {
      for (let i = 0; i < out.length; i++) {
        if (this.w - this.r < 1) {                         // ran dry: silence, then rebuffer
          out.fill(0, i);
          this.stats.underruns++;
          this.buffering = true;
          this.setTarget(this.target * 1.5);
          this.calm = 0;
          break;
        }
        out[i] = this.buf[this.r % n];
        this.r++;
        this.stats.played++;
      }
    }
    this.calm += out.length / sampleRate;
    if (this.calm > 10 && this.target > this.minTarget) { this.setTarget(this.target * 0.8); this.calm = 0; }
    if (currentTime >= this.next) {
      this.next = currentTime + 0.25;
      this.port.postMessage({ ...this.stats, fill: (this.w - this.r) / sampleRate,
                              prebuffer: this.target / sampleRate,
                              buffering: this.buffering, time: currentTime });
    }
    return true;
  }
}

class Tap extends AudioWorkletProcessor {
  constructor() {
    super();
    this.rec = null;
    this.port.onmessage = (e) => {
      if (e.data === "start") { this.rec = []; this.t0 = null; }
      else if (e.data === "stop") {
        const all = this.rec || [];
        let len = 0;
        for (const c of all) len += c.length;
        const x = new Float32Array(len);
        let o = 0;
        for (const c of all) { x.set(c, o); o += c.length; }
        this.rec = null;
        this.port.postMessage({ samples: x, t0: this.t0 }, [x.buffer]);
      }
    };
  }

  process(inputs, outputs) {
    const inp = inputs[0] && inputs[0][0], out = outputs[0][0];
    if (inp) out.set(inp); else out.fill(0);
    if (this.rec) {
      if (this.t0 === null) this.t0 = currentTime;         // context time of the first recorded sample
      this.rec.push(Float32Array.from(inp || out));
    }
    return true;
  }
}

class Mic extends AudioWorkletProcessor {
  constructor() {
    super();
    this.block = new Int16Array(sampleRate / 50);
    this.n = 0;
  }

  process(inputs) {
    const inp = inputs[0] && inputs[0][0];
    if (!inp) return true;
    for (let i = 0; i < inp.length; i++) {
      const v = Math.max(-1, Math.min(1, inp[i]));
      this.block[this.n++] = v < 0 ? v * 32768 : v * 32767;
      if (this.n === this.block.length) {
        this.port.postMessage(this.block.buffer, [this.block.buffer]);
        this.block = new Int16Array(sampleRate / 50);
        this.n = 0;
      }
    }
    return true;
  }
}

registerProcessor("thd74-player", Player);
registerProcessor("thd74-tap", Tap);
registerProcessor("thd74-mic", Mic);
