// SPDX-License-Identifier: MIT
// TH-D74 emulator panel: LCD stream, keys, PTT, volume knob, tuning knob, start/stop. Talks to emu/panel/panel.py.
// The radio is drawn from a face (art/faces/*.json, art/layout.json): the art, where the LCD goes, every key's hit
// area and every label; a theme picks a face and its colours (see emu/panel/art/README.md).
"use strict";
(async () => {
  const $ = (id) => document.getElementById(id);
  const status = $("status"), imageSel = $("image"), runBtn = $("run");
  // The LCD outlives a change of face: the same canvas moves into the new drawing.
  const lcdFrame = document.createElement("div");
  lcdFrame.className = "lcd-frame";
  lcdFrame.innerHTML = '<canvas id="lcd" width="240" height="180" aria-label="LCD"></canvas>' +
                       '<div id="overlay" class="overlay"><span id="overlay-text">off</span></div>';
  const lcd = lcdFrame.querySelector("#lcd"), ctx = lcd.getContext("2d"), img = ctx.createImageData(240, 180);
  const overlay = lcdFrame.querySelector("#overlay"), overlayText = lcdFrame.querySelector("#overlay-text");
  let layout = null, refit = () => {};
  window.addEventListener("resize", () => refit());
  let state = { phase: "off" }, seq = -1, imagesSig = "";
  const delBtn = $("delete");
  const want = new URLSearchParams(location.search).get("mode");

  const post = (path, body) => fetch(path, {
    method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body || {}),
  }).then((r) => r.json()).then((s) => { if (s.phase) show(s); return s; }).catch(() => ({}));

  // ------------------------------------------------------------- radio from the layout
  function buildRadio(L, svg) {
    const root = $("radio"), pct = (v, of) => `${(100 * v / of).toFixed(3)}%`;
    const place = (el, r) => {
      el.style.left = pct(r.x, L.width); el.style.top = pct(r.y, L.height);
      el.style.width = pct(r.w, L.width); el.style.height = pct(r.h, L.height);
      return el;
    };
    const em = (px) => `calc(${px} / ${L.width} * var(--skin-w))`;     // art pixels -> page size
    root.innerHTML = "";
    const skin = document.createElement("div");
    skin.className = "skin";
    skin.style.setProperty("--art-w", L.width);
    skin.style.setProperty("--art-h", L.height);
    const colors = L.colors || {};
    if (colors.label) skin.style.setProperty("--label", colors.label);
    if (colors.sub) skin.style.setProperty("--sub", colors.sub);
    if (colors.press) skin.style.setProperty("--press", colors.press);
    if (colors.small) skin.style.setProperty("--small", colors.small);
    if (colors.letters) skin.style.setProperty("--letters", colors.letters);
    if (svg) {                                            // inline, so a theme's CSS variables reach the drawing
      const art = document.createElement("div");
      art.className = "art";                              // ids get a prefix: they must not hide the page's own
      art.innerHTML = svg.replace(/\bid="([^"]+)"/g, 'id="art-$1"').replace(/url\(#/g, "url(#art-");
      skin.dataset.art = art.querySelector("svg") ? "loaded" : "missing";
      skin.append(art);
    } else {
      const art = document.createElement("img");
      art.className = "art"; art.alt = ""; art.draggable = false;
      art.src = `/art/${L.art}`;
      art.addEventListener("load", () => { skin.dataset.art = "loaded"; });
      art.addEventListener("error", () => { skin.dataset.art = "missing"; });
      skin.append(art);
    }
    skin.append(place(lcdFrame, L.lcd));
    for (const t of L.labels || []) {
      const el = document.createElement("div");
      el.className = "label";
      el.textContent = t.text;
      el.style.left = pct(t.x, L.width); el.style.top = pct(t.y, L.height);
      el.style.fontSize = em(t.size || 12);
      if (t.color) el.style.color = t.color;
      if (t.weight) el.style.fontWeight = t.weight;
      if (t.spacing) el.style.letterSpacing = `${t.spacing}em`;
      skin.append(el);
    }
    // A key shows its label; a keypad key (one with "sub") the digit large at left with its letters beneath and,
    // at right, the second function (small, reached with F) above the main function. Other keys: the second
    // function small above the label.
    const span = (cls, text, px) => {
      const e = document.createElement("span");
      e.className = cls; e.textContent = text; e.style.fontSize = em(px);
      return e;
    };
    for (const k of L.keys) {
      const b = place(document.createElement("button"), k);
      b.className = `key shape-${k.shape || "rect"}` + (k.sub ? " pad" : "");
      b.dataset.key = k.key;
      b.title = k.title || [k.key, k.sub, k.small && `F: ${k.small}`].filter(Boolean).join(" \u00b7 ");
      const main = k.label ?? k.key;
      if (k.drawn) {
        b.setAttribute("aria-label", b.title);            // the drawing shows the legends itself
      } else if (k.sub) {
        const d = document.createElement("span"), fn = document.createElement("span");
        d.className = "pad-d"; fn.className = "pad-f";
        d.append(span("k-label", main, k.size || 25));
        if (k.letters) d.append(span("k-letters", k.letters, 9.5));
        if (k.small) fn.append(span("k-small", k.small, 9.5));
        fn.append(span("k-sub", k.sub, 12.5));
        b.append(d, fn);
      } else {
        if (k.small) b.append(span("k-small", k.small, 9.5));
        b.append(span("k-label", main, k.size || (k.shape === "side" ? 13 : 15)));
      }
      skin.append(b);
    }
    if (L.led) {
      const led = place(document.createElement("div"), L.led);
      led.className = "led"; led.id = "led";
      skin.append(led);
    }
    if (L.knob) {
      const kn = place(document.createElement("div"), L.knob);
      kn.className = "knob"; kn.id = "knob"; kn.tabIndex = 0;
      kn.setAttribute("role", "slider");
      kn.setAttribute("aria-label", "Volume knob");
      kn.innerHTML = `<span class="knob-val" style="font-size:${em(12)}"></span>`;
      skin.append(kn);
    }
    if (L.encoder) {                                      // after the knob: it stands on top of it
      const en = place(document.createElement("div"), L.encoder);
      en.className = "encoder"; en.id = "encoder"; en.tabIndex = 0;
      en.setAttribute("role", "spinbutton");
      en.setAttribute("aria-label", "Tuning knob");
      en.title = "Tuning knob (wheel, drag left/right, or [ and ]): one detent per step";
      skin.append(en);
    }
    root.append(skin);
    const fit = () => {                                   // as large as fits, art aspect kept
      const avail = window.innerHeight - root.getBoundingClientRect().top - 40;
      const w = Math.max(240, Math.min(root.clientWidth - 8, avail * L.width / L.height, L.width * 1.5));
      skin.style.setProperty("--skin-w", `${w}px`);
    };
    refit = fit;
    fit();
  }

  // ------------------------------------------------------------- volume knob (ADC CH3)
  let knob = null, vol = 128, volTimer = null;
  function setVol(v, send = true) {
    const k = (layout && layout.knob) || { min: 0, max: 200 };
    vol = Math.max(k.min, Math.min(k.max, Math.round(v)));
    if (knob) {
      knob.setAttribute("aria-valuenow", vol);
      knob.title = `Volume knob ${vol} (wheel, drag or + / -)`;
      knob.querySelector(".knob-val").textContent = vol;
      knob.style.setProperty("--turn", (vol - k.min) / (k.max - k.min));
    }
    if (send) {
      clearTimeout(volTimer);
      volTimer = setTimeout(() => post("/api/volume", { value: vol }), 80);
    }
  }
  function bindKnob() {
    knob = $("knob");
    if (!knob) return;
    setVol(vol, false);
    knob.addEventListener("wheel", (e) => { e.preventDefault(); setVol(vol + (e.deltaY < 0 ? 4 : -4)); }, { passive: false });
    knob.addEventListener("pointerdown", (e) => {
      knob.setPointerCapture(e.pointerId);
      const y0 = e.clientY, v0 = vol;
      knob.classList.add("held");
      const move = (m) => setVol(v0 + (y0 - m.clientY));
      const up = () => { knob.classList.remove("held"); knob.removeEventListener("pointermove", move);
                         knob.removeEventListener("pointerup", up); };
      knob.addEventListener("pointermove", move);
      knob.addEventListener("pointerup", up);
    });
    knob.addEventListener("keydown", (e) => {
      if (e.key === "ArrowUp" || e.key === "ArrowRight") { e.preventDefault(); e.stopPropagation(); setVol(vol + 4); }
      if (e.key === "ArrowDown" || e.key === "ArrowLeft") { e.preventDefault(); e.stopPropagation(); setVol(vol - 4); }
    });
  }

  // ------------------------------------------------------------- tuning knob (encoder ENC1/ENC2)
  // Detents are summed for 50 ms and sent as one /api/encoder; QEMU plays them one quadrature cycle at a time.
  let encSteps = 0, encTimer = null;
  function turn(n) {
    encSteps += n;
    if (!encTimer) encTimer = setTimeout(() => {
      const n = encSteps; encSteps = 0; encTimer = null;
      if (n) post("/api/encoder", { steps: n });
    }, 50);
  }
  function bindEncoder() {
    const enc = $("encoder");
    if (!enc) return;
    let wheelAcc = 0;
    enc.addEventListener("wheel", (e) => {                // one detent per notch (deltaY ~100), clockwise = up
      e.preventDefault(); e.stopPropagation();
      wheelAcc += e.deltaY;
      while (Math.abs(wheelAcc) >= 50) { const d = wheelAcc < 0 ? 1 : -1; turn(d); wheelAcc += d * 100; }
    }, { passive: false });
    enc.addEventListener("pointerdown", (e) => {          // drag: 12 px to the right = one detent clockwise
      e.stopPropagation();
      enc.setPointerCapture(e.pointerId);
      let x0 = e.clientX;
      enc.classList.add("held");
      const move = (m) => { while (m.clientX - x0 >= 12) { turn(1); x0 += 12; }
                            while (x0 - m.clientX >= 12) { turn(-1); x0 -= 12; } };
      const up = () => { enc.classList.remove("held"); enc.removeEventListener("pointermove", move);
                         enc.removeEventListener("pointerup", up); };
      enc.addEventListener("pointermove", move);
      enc.addEventListener("pointerup", up);
    });
    enc.addEventListener("keydown", (e) => {
      if (e.key === "ArrowUp" || e.key === "ArrowRight") { e.preventDefault(); e.stopPropagation(); turn(1); }
      if (e.key === "ArrowDown" || e.key === "ArrowLeft") { e.preventDefault(); e.stopPropagation(); turn(-1); }
    });
  }

  // ------------------------------------------------------------- state
  function show(s) {
    state = s;
    const sig = (s.images || []).map((i) => `${i.name}=${i.label}`).join("|");
    if (s.images && sig !== imagesSig) {
      const keep = imageSel.value;
      imagesSig = sig;
      imageSel.innerHTML = "";
      for (const im of s.images) imageSel.add(new Option(im.label, im.name));
      if (s.images.some((i) => i.name === keep)) imageSel.value = keep;
      else if (want && s.images.some((i) => i.name === want)) imageSel.value = want;
    }
    if (s.mode && document.activeElement !== imageSel) imageSel.value = s.mode;
    const cur = (s.images || []).find((i) => i.name === imageSel.value);
    delBtn.hidden = !(cur && cur.imported);
    delBtn.disabled = !!(s.importer && s.importer.running);
    runBtn.textContent = s.phase === "off" ? "Start" : "Stop";
    const label = (s.images || []).find((i) => i.name === s.mode);
    let text;
    if (s.phase === "off" && !(s.images || []).length) {
      text = "No firmware image yet.\nImport your own Kenwood V1.11 updater (Import… above).";
      status.textContent = "no image";
    } else if (s.phase === "off") {
      text = s.error || "Off. Choose an image and press Start.";
      status.textContent = "off";
    } else if (s.phase === "booting") {
      const prev = s.boot_secs && s.boot_secs[s.mode];
      text = `Booting…\n${s.elapsed} s` + (prev ? `, last boot took ${prev} s` : "");
      status.textContent = `${label ? label.label : s.mode}: booting ${s.elapsed} s`;
    } else {
      const sp = s.audio && s.audio.rate ? s.audio.rate / 48000 : 1;   // DSP simulator speed
      status.textContent = `${label ? label.label : s.mode}` + (s.ptt ? ": TX" : ": running") +
        (sp < 0.95 ? ` (sound ${sp.toFixed(2)}x)` : "");
      status.title = sp < 0.95 ? "The DSP simulator runs slower than real time on this computer, so sound has gaps" : "";
    }
    status.className = "status " + (s.phase === "ready" ? (s.ptt ? "tx" : "ready") : "");
    const led = $("led");
    if (led) led.classList.toggle("tx", s.phase === "ready" && !!s.ptt);
    overlay.classList.toggle("hidden", s.phase === "ready");
    if (text) overlayText.innerText = text;
    document.body.dataset.phase = s.phase;
    importState(s);
  }

  // ------------------------------------------------------------- import page
  // The import runs on the server in the background; /api/state "importer" reports its step (check, decode,
  // build, boot, ready), the decode fraction and the first boot's seconds. The page shows them as a step list
  // with a bar, so it never looks frozen, and the Import button stays off while it runs.
  const imp = $("import"), impFile = $("import-file"), impGo = $("import-go"), impLog = $("import-log");
  const impProg = $("import-progress"), impSteps = $("import-steps"), impBar = $("import-bar");
  const impNote = $("import-note"), impKind = $("import-kind"), impErr = $("import-error");
  let impShown = false, impWasRunning = false, impDismissed = false, impUploading = false, impDoneAt = 0;
  let impTried = false;                                  // this page started (or saw) an import: show its steps
  let impLast = null, impLastAt = 0, impStartedAt = 0, impBarMax = 0, impSecsMax = 0;   // the last importer state, when it came, when we began
  // a local clock between two answers of the server (it reports every 0.5 s, the first boot every 2 s)
  setInterval(() => {
    const im = impLast;
    if (!impShown || !im || !im.running || impUploading) return;
    const dt = (Date.now() - impLastAt) / 1000;
    const local = { ...im, seconds: im.step === "boot" ? Math.round(im.seconds + Math.min(dt, 3)) : im.seconds };
    drawSteps(local, false);
    impNote.textContent = `Working… ${Math.round((Date.now() - (impStartedAt || impLastAt - 1000 * im.elapsed)) / 1000)} s`;
  }, 250);
  const wantImport = new URLSearchParams(location.search).has("import");
  function showImport(on) { impShown = on; imp.classList.toggle("hidden", !on); }
  function impError(text) {
    impErr.textContent = text || "";
    impErr.classList.toggle("hidden", !text);
  }
  function drawSteps(im, failed) {
    const keys = im.steps.map((x) => x.key);
    const at = keys.indexOf(im.step);
    impSteps.innerHTML = "";
    im.steps.forEach((x, n) => {
      const li = document.createElement("li");
      li.dataset.step = x.key;
      li.textContent = x.label;
      const done = im.result ? true : n < at;
      li.className = done ? "done" : n === at ? (failed ? "failed" : "active") : "";
      let t = "";
      if (n === at && !im.result && !failed) {
        if (x.key === "check" && impUploading) t = "sending the file to the emulator…";
        if (x.key === "decode") t = `${Math.round(100 * im.fraction)} %`;
        if (x.key === "boot") {
          impSecsMax = Math.max(impSecsMax, im.seconds);
          const left = im.boot_expected - impSecsMax;
          t = left > 0 ? `${impSecsMax} s, about ${left} s left` : `${impSecsMax} s, finishing…`;
        }
      }
      if (t) { const sp = document.createElement("span"); sp.className = "t"; sp.textContent = t; li.append(sp); }
      impSteps.append(li);
    });
    // the bar: decode 5-35 %, build 35-40 %, first boot 40-98 %, ready 100 %
    let pct = 0;
    if (im.result) pct = 100;
    else if (im.step === "check") pct = 3;
    else if (im.step === "decode") pct = 5 + 30 * im.fraction;
    else if (im.step === "build") pct = 37;
    else if (im.step === "boot") pct = 40 + 58 * Math.min(1, im.seconds / Math.max(1, im.boot_expected));
    else if (im.step === "ready") pct = 99;
    impBarMax = failed ? pct : Math.max(impBarMax, pct);    // never backwards (the local clock runs ahead)
    impBar.style.width = `${impBarMax.toFixed(1)}%`;
    impBar.style.background = failed ? "var(--red)" : "";
  }
  function importState(s) {
    const im = s.importer;
    if (!im) return;
    $("import-open").hidden = !im.available;
    if (!im.available) return;
    if (!impShown && !impDismissed && (wantImport || !(s.images || []).length)) showImport(true);
    if (im.running && !impShown) showImport(true);       // an import from another page or the Start menu
    if (!impShown) return;
    impGo.disabled = im.running || impUploading || !impFile.files.length;
    impFile.disabled = im.running || impUploading;
    if (im.running) impTried = true;
    impProg.classList.toggle("hidden", !impTried);
    if (im.running && (!impLast || !impLast.running)) impStartedAt = impStartedAt || Date.now() - 1000 * im.elapsed;
    if (im.running) { impLast = im; impLastAt = Date.now(); }
    if (impTried && !impUploading) {
      drawSteps(im, !!im.error);
      impKind.textContent = im.kind ? `${im.file || "This file"}: ${im.kind.text}` : (im.file ? im.file : "");
      impNote.textContent = im.running ? `Working… ${Math.round((Date.now() - (impStartedAt || Date.now())) / 1000)} s`
        : im.result ? `Ready: ${im.result.label}. Starting it…` : "";
      if (!im.running) { impLast = null; impStartedAt = 0; }
    }
    if (im.log.length) {
      impLog.textContent = im.log.join("\n") + (im.running ? "\n…" : "");
      impLog.scrollTop = impLog.scrollHeight;
    }
    impLog.className = "import-log" + (im.error ? " bad" : im.result ? " good" : "");
    if (!im.running && im.error && impTried) impError(`Not imported: ${im.error}`);
    if (impWasRunning && !im.running && im.result) {   // done: the server has selected and started it
      impDoneAt = Date.now();
      impNote.textContent = `Ready: ${im.result.label}. Starting it…`;
      impFile.value = "";
      setTimeout(() => {
        if (impDoneAt && !state.importer?.running) { showImport(false); impDoneAt = 0; impTried = false; }
      }, 2500);
    }
    if (!impUploading) impWasRunning = im.running;
  }
  impFile.addEventListener("change", () => {
    impGo.disabled = !impFile.files.length;
    impError("");
  });
  impGo.addEventListener("click", async () => {
    const f = impFile.files[0];
    if (!f) return;
    impGo.disabled = impFile.disabled = true;
    impUploading = impTried = true;
    impDoneAt = 0;
    impStartedAt = Date.now();
    impBarMax = impSecsMax = 0;
    impError("");
    impLog.className = "import-log";
    impLog.textContent = `Reading ${f.name} (${f.size} bytes)…`;
    impProg.classList.remove("hidden");
    drawSteps({ steps: (state.importer && state.importer.steps) || [{ key: "check", label: "Checking the file" }],
                step: "check", fraction: 0, seconds: 0, boot_expected: 32 }, false);
    impKind.textContent = f.name;
    impNote.textContent = "Sending the file to the emulator…";
    try {
      const r = await fetch("/api/import", { method: "POST", body: f,   // a File streams; no copy in the page
        headers: { "Content-Type": "application/octet-stream", "X-Updater-Name": f.name } });
      const j = await r.json();
      impUploading = false;
      if (!j.ok) { impError(`Not imported: ${j.error}`); impGo.disabled = impFile.disabled = false; }
      else { impWasRunning = true; show(j); }
    } catch (e) {
      impUploading = false;
      impError(`Not imported: the emulator did not answer (${e}).`);
      impGo.disabled = impFile.disabled = false;
    }
  });
  $("import-open").addEventListener("click", () => {
    impDismissed = false; impDoneAt = 0; impError("");
    impTried = !!state.importer?.running;
    showImport(true);
  });
  $("import-close").addEventListener("click", () => { impDismissed = true; showImport(false); });

  async function poll() {
    try { show(await (await fetch("/api/state")).json()); } catch (e) { status.textContent = "panel server not reachable"; }
    setTimeout(poll, state.importer && state.importer.running || impUploading ? 500 : 1000);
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
  function bindKeys() {
   for (const b of document.querySelectorAll("[data-key]")) {
    const k = b.dataset.key;
    b.addEventListener("pointerdown", (e) => { e.preventDefault(); b.setPointerCapture(e.pointerId); press(k); });
    b.addEventListener("pointerup", () => release(k));
    b.addEventListener("pointercancel", () => release(k));
    b.addEventListener("contextmenu", (e) => e.preventDefault());
   }
  }
  const KB = {
    ArrowUp: "UP", ArrowDown: "DOWN", ArrowLeft: "LEFT", ArrowRight: "RIGHT", Enter: "ENT", NumpadEnter: "ENT",
    Escape: "MENU", m: "MENU", b: "AB", f: "F", d: "MODE", o: "MONI", " ": "PTT", p: "POWER",
    "*": "STAR", "#": "HASH",
  };
  for (let i = 0; i <= 9; i++) KB[String(i)] = String(i);
  const kbKey = (e) => KB[e.key] || KB[e.key.toLowerCase()];
  window.addEventListener("keydown", (e) => {
    if (e.target === imageSel || e.target.tagName === "INPUT" || e.ctrlKey || e.altKey || e.metaKey) return;
    if (e.key === "+" || e.key === "=") { e.preventDefault(); setVol(vol + 4); return; }
    if (e.key === "-") { e.preventDefault(); setVol(vol - 4); return; }
    if (e.key === "]") { e.preventDefault(); turn(1); return; }
    if (e.key === "[") { e.preventDefault(); turn(-1); return; }
    const k = kbKey(e);
    if (!k) return;
    e.preventDefault();
    if (!e.repeat) press(k);
  });
  window.addEventListener("keyup", (e) => { const k = kbKey(e); if (k) { e.preventDefault(); release(k); } });
  window.addEventListener("blur", () => { for (const k of [...held.keys()]) release(k); });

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

  delBtn.addEventListener("click", async () => {
    const name = imageSel.options[imageSel.selectedIndex]?.text;
    if (!confirm(`Delete "${name}"?\n\nIts flash image and the radio settings saved with it are removed from this ` +
                 "computer. Your updater file is not touched; you can import it again."))
      return;
    const r = await post("/api/delete", { mode: imageSel.value });
    if (r && r.ok === false) alert(`Not deleted: ${r.error}`);
  });

  // ------------------------------------------------------------- faces and themes
  // A theme (art/faces/themes.json) = a face (a drawing with its layout) + colours for the drawing's CSS variables.
  // The choice and the operator's own colours are kept in this browser, per radio.
  const model = document.documentElement.dataset.radio || "d74", store = `radio-theme-${model}`;
  const T = await (await fetch("/art/faces/themes.json")).json();
  const themeSel = $("theme"), colorBox = $("theme-colors");
  let chosen = { id: T.default, vars: {} }, faceNow = null, shownVars = [];
  try { chosen = { ...chosen, ...JSON.parse(localStorage.getItem(store) || "{}") }; } catch (e) { /* private window */ }
  const themes = T.themes.filter((t) => !t.radio || t.radio === model);
  const faceUrl = (t) => (t.face === "radio" ? `/art/faces/${model}.json` : `/art/${t.face}`);
  async function setTheme(id, vars) {
    const t = themes.find((x) => x.id === id) || themes[0], url = faceUrl(t);
    if (url !== faceNow) {
      const L = await (await fetch(url)).json();
      const svg = /\.svg$/.test(L.art) ? await (await fetch(`/art/${L.art}`)).text() : null;
      for (const k of [...held.keys()]) release(k);
      layout = L; faceNow = url; shownVars = [];
      buildRadio(L, svg);
      bindKnob(); bindEncoder(); bindKeys();
    }
    const skin = document.querySelector(".skin"), all = { ...(layout.vars || {}), ...(t.vars || {}), ...(vars || {}) };
    for (const v of shownVars) skin.style.removeProperty(v);
    shownVars = Object.keys(all);
    for (const v of shownVars) skin.style.setProperty(v, all[v]);
    if (t.page) document.documentElement.style.setProperty("--ink", t.page); else document.documentElement.style.removeProperty("--ink");
    chosen = { id: t.id, vars: vars || {} };
    try { localStorage.setItem(store, JSON.stringify(chosen)); } catch (e) { /* not kept */ }
    themeSel.value = t.id;
    document.body.dataset.theme = t.id;
    colorBox.innerHTML = "";
    if (!layout.vars) { colorBox.textContent = "This theme has fixed colours."; return; }
    for (const [v, name] of T.colors) {
      const l = document.createElement("label"), i = document.createElement("input");
      i.type = "color"; i.value = all[v]; i.dataset.var = v;
      i.addEventListener("input", () => { chosen.vars[v] = i.value; skin.style.setProperty(v, i.value);
        try { localStorage.setItem(store, JSON.stringify(chosen)); } catch (e) { /* not kept */ } });
      l.append(i, name); colorBox.append(l);
    }
    const b = document.createElement("button");
    b.className = "tool"; b.textContent = "Reset colours"; b.id = "theme-reset";
    b.addEventListener("click", () => setTheme(chosen.id, {}));
    colorBox.append(b);
  }
  for (const t of themes) themeSel.add(new Option(t.name, t.id));
  themeSel.addEventListener("change", () => setTheme(themeSel.value, {}));
  $("theme-edit").addEventListener("click", () => {
    const on = colorBox.classList.toggle("hidden");
    $("theme-edit").classList.toggle("on", !on); refit();
  });
  await setTheme(chosen.id, chosen.vars);

  // for artwork scripts (art/panel.js) and tests; ptt_local = PTT held on this page (gates the microphone)
  window.thd74 = { press, release, post, setVol, setTheme, get layout() { return layout; }, state: () => ({ ...state, ptt_local: held.has("PTT") }) };
  document.dispatchEvent(new CustomEvent("thd74:ready"));
  // keeps a server started with --idle-exit (the Windows launcher) alive while this page is open
  try { new EventSource("/api/presence"); } catch (e) { /* older browser: the server just stays up */ }
  poll();
  frames();
})();
