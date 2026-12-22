// SPDX-License-Identifier: MIT
// TH-D74 emulator panel: LCD stream, keys, PTT, start/stop. Talks to emu/panel/panel.py.
"use strict";
(() => {
  const $ = (id) => document.getElementById(id);
  const lcd = $("lcd"), ctx = lcd.getContext("2d"), img = ctx.createImageData(240, 180);
  const overlay = $("overlay"), overlayText = $("overlay-text"), status = $("status");
  const imageSel = $("image"), runBtn = $("run");
  let state = { phase: "off" }, seq = -1;
  const want = new URLSearchParams(location.search).get("mode");

  const post = (path, body) => fetch(path, {
    method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body || {}),
  }).then((r) => r.json()).then((s) => { if (s.phase) show(s); return s; }).catch(() => ({}));

  // ------------------------------------------------------------- state
  function show(s) {
    state = s;
    if (s.images && imageSel.options.length !== s.images.length) {
      imageSel.innerHTML = "";
      for (const im of s.images) imageSel.add(new Option(im.label, im.name));
      if (want && s.images.some((i) => i.name === want)) imageSel.value = want;
    }
    if (s.mode && document.activeElement !== imageSel) imageSel.value = s.mode;
    runBtn.textContent = s.phase === "off" ? "Start" : "Stop";
    const label = (s.images || []).find((i) => i.name === s.mode);
    let text;
    if (s.phase === "off") {
      text = s.error || "Off. Choose an image and press Start.";
      status.textContent = "off";
    } else if (s.phase === "booting") {
      const prev = s.boot_secs && s.boot_secs[s.mode];
      text = `Booting… (about 2-3 minutes)\n${s.elapsed} s` + (prev ? `, last boot took ${prev} s` : "");
      status.textContent = `${label ? label.label : s.mode}: booting ${s.elapsed} s`;
    } else {
      status.textContent = `${label ? label.label : s.mode}` + (s.ptt ? ": TX" : ": running");
    }
    status.className = "status " + (s.phase === "ready" ? (s.ptt ? "tx" : "ready") : "");
    overlay.classList.toggle("hidden", s.phase === "ready");
    if (text) overlayText.innerText = text;
    document.body.dataset.phase = s.phase;
  }

  async function poll() {
    try { show(await (await fetch("/api/state")).json()); } catch (e) { status.textContent = "panel server not reachable"; }
    setTimeout(poll, 1000);
  }

  // ------------------------------------------------------------- LCD
  async function frames() {
    for (;;) {
      try {
        if (state.phase === "off") { await new Promise((r) => setTimeout(r, 500)); continue; }
        const r = await fetch(`/api/frame?since=${seq}`);
        if (r.status === 200) {
          seq = +r.headers.get("X-Seq");
          const rgb = new Uint8Array(await r.arrayBuffer());
          const px = img.data;
          for (let i = 0, j = 0; i < rgb.length; i += 3, j += 4) {
            px[j] = rgb[i]; px[j + 1] = rgb[i + 1]; px[j + 2] = rgb[i + 2]; px[j + 3] = 255;
          }
          ctx.putImageData(img, 0, 0);
          lcd.dataset.seq = seq;
        } else if (r.status !== 204) {
          await new Promise((res) => setTimeout(res, 500));
        }
      } catch (e) { await new Promise((res) => setTimeout(res, 1000)); }
    }
  }

  // ------------------------------------------------------------- keys
  const MIN_HOLD = 150;            // ms: a click shorter than this is held this long, so the firmware sees it
  const held = new Map();          // key -> press time
  function press(key) {
    if (held.has(key) || state.phase === "off") return;
    held.set(key, performance.now());
    for (const b of document.querySelectorAll(`[data-key="${key}"]`)) b.classList.add("held");
    post("/api/key", { key, down: true });
  }
  function release(key) {
    if (!held.has(key)) return;
    const t = performance.now() - held.get(key);
    held.delete(key);
    for (const b of document.querySelectorAll(`[data-key="${key}"]`)) b.classList.remove("held");
    setTimeout(() => post("/api/key", { key, down: false }), Math.max(0, MIN_HOLD - t));
  }
  for (const b of document.querySelectorAll("[data-key]")) {
    const k = b.dataset.key;
    b.addEventListener("pointerdown", (e) => { e.preventDefault(); b.setPointerCapture(e.pointerId); press(k); });
    b.addEventListener("pointerup", () => release(k));
    b.addEventListener("pointercancel", () => release(k));
    b.addEventListener("contextmenu", (e) => e.preventDefault());
  }
  const KB = {
    ArrowUp: "UP", ArrowDown: "DOWN", ArrowLeft: "LEFT", ArrowRight: "RIGHT", Enter: "ENT", NumpadEnter: "ENT",
    Escape: "MENU", m: "MENU", b: "AB", f: "F", d: "MODE", o: "MONI", " ": "PTT", p: "POWER",
    "*": "STAR", "#": "HASH",
  };
  for (let i = 0; i <= 9; i++) KB[String(i)] = String(i);
  const kbKey = (e) => KB[e.key] || KB[e.key.toLowerCase()];
  window.addEventListener("keydown", (e) => {
    if (e.target === imageSel || e.ctrlKey || e.altKey || e.metaKey) return;
    const k = kbKey(e);
    if (!k) return;
    e.preventDefault();
    if (!e.repeat) press(k);
  });
  window.addEventListener("keyup", (e) => { const k = kbKey(e); if (k) { e.preventDefault(); release(k); } });
  window.addEventListener("blur", () => { for (const k of [...held.keys()]) release(k); });

  $("vol").addEventListener("change", (e) => post("/api/volume", { value: +e.target.value }));
  runBtn.addEventListener("click", () => {
    if (state.phase === "off") post("/api/start", { mode: imageSel.value });
    else post("/api/stop");
  });
  imageSel.addEventListener("change", () => { if (state.phase !== "off") post("/api/start", { mode: imageSel.value }); });
  $("reset").addEventListener("click", () => {
    const name = imageSel.options[imageSel.selectedIndex]?.text;
    if (confirm(`Discard the saved settings of "${name}" and go back to the original image?`))
      post("/api/reset", { mode: imageSel.value });
  });

  window.thd74 = { press, release, post, state: () => state };   // for artwork scripts (art/panel.js)
  poll();
  frames();
})();
