#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Draw the panel's lifelike faces: faces/d74.svg + d74.json and faces/d75.svg + d75.json.

    python3 emu/panel/art/build_faces.py

Our own vector drawings of the TH-D74 and TH-D75 fronts, made from measured proportions. No photo, no maker's logo.
Every colour is a CSS variable with a default, so a theme only sets variables (faces/themes.json, static/panel.js):
  --case body   --glass display window   --deck keypad plate   --key key caps   --ink main legends   --fn second-function legends
  --trim cursor ring edge   --model model name   --mark knob mark
Units: U = drawing units (about 0.1 mm of screen drawing); the art is 2 px per unit.
"""
import json
import math
from pathlib import Path

HERE = Path(__file__).resolve().parent / "faces"
S, X0, Y0, W, H = 2, 15, 40, 836, 1592                       # px = (u + offset) * S
PAD = [("1", "@", "M\u25b8V", "VFO"), ("2", "ABC", "M.IN", "MR"), ("3", "DEF", "C.IN", "CALL"),
       ("4", "GHI", "NEW", "MSG"), ("5", "JKL", "APRS", "LIST"), ("6", "MNO", "OBJ", "BCN"),
       ("7", "PQRS", "SHIFT", "REV"), ("8", "TUV", "T.SEL", "TONE"), ("9", "WXYZ", "ATT", "PF1"),
       ("STAR", "", "FINE", "MHz"), ("0", "", "POS", "MARK"), ("HASH", "", "STEP", "PF2")]
DEFAULTS = {
    "d74": {"case": "#222427", "glass": "#08090c", "deck": "#1c1e21", "key": "#17181a", "ink": "#ece7e4", "fn": "#e3dc4a",
            "trim": "#7c2a26", "model": "#d5d8dc", "mark": "#d8452e"},
    "d75": {"case": "#2b2c2e", "glass": "#0b0b0d", "deck": "#1a1b1d", "key": "#101113", "ink": "#f4f4f2", "fn": "#8cc4f0",
            "trim": "#9a9da1", "model": "#b7a58a", "mark": "#d8372a"},
}
FONT = "'Helvetica Neue',Helvetica,Arial,'Liberation Sans',sans-serif"


class Face:
    def __init__(self, name):
        self.name, self.o, self.keys, self.d = name, [], [], DEFAULTS[name]

    def c(self, v, mix=None, pct=0):
        """CSS colour: a variable, optionally mixed with pct % of white/black."""
        base = f"var(--{v},{self.d[v]})"
        return f"color-mix(in srgb,{base} {100 - pct}%,{mix})" if mix else base

    def add(self, s):
        self.o.append(s)

    def path(self, d, fill="none", stroke=None, sw=1, extra=""):
        st = f"fill:{fill};" + (f"stroke:{stroke};stroke-width:{sw};" if stroke else "")
        self.add(f'<path d="{d}" style="{st}" {extra}/>')

    def rect(self, x, y, w, h, r=0, fill="none", stroke=None, sw=1, extra=""):
        st = f"fill:{fill};" + (f"stroke:{stroke};stroke-width:{sw};" if stroke else "")
        self.add(f'<rect x="{x:g}" y="{y:g}" width="{w:g}" height="{h:g}" rx="{r:g}" style="{st}" {extra}/>')

    def text(self, x, y, s, size, fill, anchor="middle", weight=700, wide=1.0, spacing=0):
        s = s.replace("&", "&amp;")
        self.add(f'<text transform="translate({x:g} {y:g}) scale({wide:g} 1)" text-anchor="{anchor}" dominant-baseline="central" '
                 f'style="fill:{fill};font:{weight} {size:g}px {FONT};letter-spacing:{spacing:g}em">{s}</text>')

    def key(self, k, x, y, w, h, shape="rect", **extra):
        self.keys.append({"key": k, "x": round((x + X0) * S, 1), "y": round((y - Y0) * S, 1), "w": round(w * S, 1), "h": round(h * S, 1),
                          "shape": shape, "drawn": True, "label": {"STAR": "\u2217", "HASH": "#"}.get(k, k), **extra})

    def defs(self):
        c = self.c
        st = lambda off, col: f'<stop offset="{off}" style="stop-color:{col}"/>'
        self.add("<defs>"
                 '<linearGradient id="gCase" x1="0" x2="1" y1="0" y2="0">' + st(0, c("case", "black", 45)) + st(.05, c("case", "white", 14)) +
                 st(.13, c("case")) + st(.5, c("case", "white", 4)) + st(.87, c("case")) + st(.95, c("case", "white", 9)) + st(1, c("case", "black", 50)) + "</linearGradient>"
                 '<linearGradient id="gFall" x1="0" x2="0" y1="0" y2="1"><stop offset="0" stop-color="#fff" stop-opacity=".07"/><stop offset=".25" stop-color="#fff" stop-opacity="0"/>'
                 '<stop offset=".8" stop-color="#000" stop-opacity="0"/><stop offset="1" stop-color="#000" stop-opacity=".45"/></linearGradient>'
                 '<linearGradient id="gKey" x1="0" x2="0" y1="0" y2="1">' + st(0, c("key", "white", 13)) + st(.18, c("key", "white", 4)) + st(1, c("key", "black", 25)) + "</linearGradient>"
                 '<linearGradient id="gKnob" x1="0" x2="1" y1="0" y2="0">' + st(0, c("case", "black", 65)) + st(.28, c("case", "white", 20)) + st(.45, c("case", "white", 5)) +
                 st(.8, c("case", "black", 35)) + st(1, c("case", "black", 70)) + "</linearGradient>"
                 '<linearGradient id="gGlass" x1="0" x2="1" y1="0" y2="1">' + st(0, c("glass", "white", 9)) + st(.35, c("glass", "white", 2)) + st(.36, c("glass")) + st(1, c("glass")) + "</linearGradient>"
                 '<radialGradient id="gRing" cx=".5" cy=".35" r=".75">' + st(0, c("key", "white", 20)) + st(.6, c("key", "white", 6)) + st(1, c("key", "black", 20)) + "</radialGradient>"
                 '<linearGradient id="gTrim" x1="0" x2="1" y1="0" y2="1">' + st(0, c("trim", "white", 45)) + st(.4, c("trim")) + st(.75, c("trim", "black", 45)) + st(1, c("trim", "white", 15)) + "</linearGradient>"
                 '<filter id="fGrain" x="0" y="0" width="100%" height="100%"><feTurbulence type="fractalNoise" baseFrequency="1.1" numOctaves="2" seed="4"/>'
                 '<feColorMatrix values="0 0 0 0 1  0 0 0 0 1  0 0 0 0 1  0 0 0 .13 -.02"/><feComposite in2="SourceGraphic" operator="in"/></filter>'
                 '<filter id="fDrop" x="-15%" y="-8%" width="130%" height="120%"><feDropShadow dx="0" dy="7" stdDeviation="8" flood-color="#000" flood-opacity=".55"/></filter>'
                 '<pattern id="pDia" width="12" height="12" patternUnits="userSpaceOnUse"><path d="M6 0L12 6L6 12L0 6Z" fill="none" stroke="#fff" stroke-opacity=".045" stroke-width=".9"/></pattern>'
                 "</defs>")

    def antenna(self, x, w, y1):
        self.rect(x, 20, w, y1 - 20, 0, "url(#gKnob)", "#000", .8)
        for gx in (x + w * .16, x + w * .64):
            self.path(f"M{gx:g} 20V72C{gx:g} 92 {gx + 3:g} 100 {gx + 4:g} 100C{gx + 5:g} 100 {gx + 8:g} 92 {gx + 8:g} 72V20Z", "#000", None, 1, 'opacity=".38"')

    def knobs(self, cx, dy=0):
        c = self.c
        y = lambda v: v + dy
        self.path(f"M{cx - 50} {y(152)}L{cx - 49} {y(118)}L{cx - 45} {y(115)}H{cx + 46}L{cx + 50} {y(118)}L{cx + 51} {y(152)}L{cx + 47} {y(156)}H{cx - 46}Z", "url(#gKnob)", "#000", .8)
        for i in range(8):                                    # grip ribs of the volume ring
            a = math.radians(-78 + i * 22.3); x = cx + 48 * math.sin(a); w = max(1.4, 6.5 * math.cos(a))
            self.rect(x - w / 2, y(118), w, 34, 1.2, "#000", None, 1, 'opacity=".5"')
            self.rect(x + w / 2, y(118), .9, 34, .4, "#fff", None, 1, 'opacity=".13"')
        self.rect(cx - 34.5, y(117), 4.2, 36, 1, c("mark"))
        self.rect(cx - 29, y(106), 58, 11, 1, c("case", "black", 60))
        self.path(f"M{cx - 32} {y(109)}V{y(63)}L{cx - 28} {y(58)}H{cx + 28}L{cx + 32} {y(63)}V{y(109)}Z", "url(#gKnob)", "#000", .8)
        self.rect(cx - 33.5, y(68), 67, 32, 1.5, c("case", "black", 45))
        for i in range(13):
            a = math.radians(-84 + 14 * i); x = cx + 33 * math.sin(a)
            for r in range(6):
                w = max(.6, 5.4 * math.cos(a))
                self.path(f"M{x - w / 2:.2f} {y(71 + r * 5.2):g}L{x:.2f} {y(68.6 + r * 5.2):g}L{x + w / 2:.2f} {y(71 + r * 5.2):g}L{x:.2f} {y(73.2 + r * 5.2):g}Z", c("case", "white", 16), None, 1, 'opacity=".75"')
        self.enc, self.vol = (cx - 34, y(57), 68, 54), (cx - 51, y(112), 103, 45)

    def side(self, x, y, h, w=9, ribs=0):
        self.rect(x, y, w, h, 3, "url(#gKnob)", "#000", .8)
        for i in range(ribs):
            self.rect(x + 1, y + h * (.2 + .6 * i / max(1, ribs - 1)) - 2, w - 3, 4, 1.8, self.c("case", "white", 17), "#000", .4)

    def legends(self, x, y, w, h, k, letters, fn, main):
        c = self.c
        if k == "STAR":
            for a in (0, 60, 120):
                self.path(f"M{x + 9} {y + 10}H{x + 21}", "none", c("ink"), 2.3, f'transform="rotate({a} {x + 15} {y + 10})"')
        else:
            self.text(x + 15.5, y + 9.6, "#" if k == "HASH" else k, 11, c("ink"), weight=800, wide=1.38)
        if letters:
            self.text(x + 16, y + 23, letters, 7.1, c("ink"), weight=500)
        self.text(x + w - 8, y + 9, fn, 7.8, c("fn"), "end", 600)
        self.text(x + w - 8, y + 23.4, main, 9.6, c("ink"), "end", 600)

    def two(self, x, y, w, h, fn, main):
        self.text(x + w / 2, y + h * .27, fn, 7.8, self.c("fn"), weight=600)
        self.text(x + w / 2, y + h * .69, main, 9.8, self.c("ink"), weight=600)

    def fkey(self, x, y, w, h):
        cx, cy, i = x + w / 2, y + h * .24, self.c("ink")
        self.path(f"M{cx - 7} {cy}H{cx + 2.4}M{cx - 6} {cy}V{cy + 3}M{cx - 3} {cy}V{cy + 2.6}", "none", i, 1.7)
        self.add(f'<circle cx="{cx + 4.6:g}" cy="{cy:g}" r="2.6" style="fill:none;stroke:{i};stroke-width:1.7"/>')
        self.text(cx, y + h * .67, "F", 11, i, weight=800, wide=1.15)
        for s in (-1, 1):
            self.path(f"M{cx + s * 9} {y + h * .52}q{s * 3} 0 {s * 3} 2.4v5q0 2.4 {-s * 3} 2.4", "none", self.c("fn"), 1.5)

    def ring_keys(self, cx, cy, r=49, e=21):
        self.key("UP", cx - 26, cy - r, 52, r - e - 1, "arrow"); self.key("DOWN", cx - 26, cy + e + 1, 52, r - e - 1, "arrow")
        self.key("LEFT", cx - r, cy - 26, r - e - 1, 52, "arrow"); self.key("RIGHT", cx + e + 1, cy - 26, r - e - 1, 52, "arrow")

    def arrows(self, cx, cy, d, col):
        for a in (0, 90, 180, 270):
            self.path(f"M{cx - 4.3} {cy - d + 3.4}H{cx + 4.3}L{cx} {cy - d - 3.6}Z", col, None, 1, f'transform="rotate({a} {cx} {cy})"')

    def write(self, lcd, led):
        head = (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}">\n'
                f"<!-- SPDX-License-Identifier: MIT. Original drawing (build_faces.py). No photo, no maker's logo. -->\n"
                f'<g transform="scale({S}) translate({X0} {-Y0})">')
        (HERE / f"{self.name}.svg").write_text(head + "\n".join(self.o) + "</g></svg>\n")
        box = lambda t: {"x": round((t[0] + X0) * S, 1), "y": round((t[1] - Y0) * S, 1), "w": round(t[2] * S, 1), "h": round(t[3] * S, 1)}
        L = {"_comment": "Generated by build_faces.py; fields as in ../layout.json. drawn: the art shows this key's legends itself.",
             "_license": "SPDX-License-Identifier: MIT", "art": f"faces/{self.name}.svg", "width": W, "height": H, "lcd": box(lcd), "keys": self.keys,
             "knob": {**box(self.vol), "min": 0, "max": 200, "value": 128}, "encoder": box(self.enc), "led": box(led), "labels": [],
             "colors": {"press": "#7fb2e6"}, "vars": {f"--{k}": v for k, v in self.d.items()}}
        (HERE / f"{self.name}.json").write_text(json.dumps(L, indent=1) + "\n")


def d74():
    f = Face("d74"); c = f.c; f.defs(); cx = 192.6
    f.antenna(69, 83, 156); f.knobs(287)
    f.side(17, 239, 137, 12, 5); f.side(17, 415, 47, 12); f.side(356, 287, 60, 12)
    mir = lambda x: 2 * cx - x
    body = (f"M61 153H{mir(61):g}L{mir(56):g} 160Q{mir(40):g} 163 {mir(33):g} 181L{mir(26):g} 193V640L{mir(32.5):g} 650V802Q{mir(33):g} 830 {mir(60):g} 830"
            f"H60Q33 830 32.5 802V650L26 640V193L33 181Q40 163 56 160Z")
    f.path(body, "url(#gCase)", "#000", 1, 'filter="url(#fDrop)"'); f.path(body, "#fff", None, 1, 'filter="url(#fGrain)"'); f.path(body, "url(#gFall)")
    f.path(f"M37 200V634L32.5 650M{mir(37):g} 200V634L{mir(32.5):g} 650", "none", "#000", 1.4, 'opacity=".45"')
    f.path(f"M38.4 200V634M{mir(35.6):g} 200V634", "none", "#fff", .7, 'opacity=".12"')
    f.path(f"M50 168Q{cx} 158 {mir(50):g} 168", "none", "#fff", .8, 'opacity=".12"')
    front = f"M61 182Q{cx} 172 {mir(61):g} 182V640C{mir(61):g} 712 {mir(80):g} 776 {mir(106):g} 785Q{cx} 799 106 785C80 776 61 712 61 640Z"
    f.path(front, c("deck"), "#000", 2); f.path(front, "none", "#fff", .7, 'opacity=".16"')
    f.path(f"M65.5 189Q{cx} 182 {mir(65.5):g} 189V418H65.5Z", "url(#gGlass)", "#000", 1)
    strip = f"M65.5 421H{mir(65.5):g}V452H258C240 452 230 434.5 210 434.5H175C155 434.5 145 452 127 452H65.5Z"
    f.path(strip, "url(#gCase)", "#000", .8); f.path("M127 452.6C145 452.6 155 435.3 175 435.3H210C230 435.3 240 452.6 258 452.6", "none", "#fff", .8, 'opacity=".22"')
    f.text(cx, 209, "TH-D74", 14, c("model"), weight=500, wide=1.25, spacing=.06)
    f.text(276, 407, "MIC", 6.6, c("model", "black", 45), weight=600, spacing=.12)
    f.rect(136, 156, 13, 6, 1.5, "#05210c", "#000", .6)
    f.rect(89.5, 225, 206, 157, 4, "#000")
    # cursor ring: smoked key with a coloured edge
    ry, r = 505, 48
    oct_ = lambda r, k: "M" + "L".join(f"{cx + x * r:.1f} {ry + y * r:.1f}" for x, y in ((-k, -1), (k, -1), (1, -k), (1, k), (k, 1), (-k, 1), (-1, k), (-1, -k))) + "Z"
    f.path(oct_(r + 3, .46), "#050506", "#000", 2, 'stroke-linejoin="round"')
    f.path(oct_(r - 1, .5), "url(#gRing)", "url(#gTrim)", 2.2, 'stroke-linejoin="round"')
    for a in (0, 90, 180, 270):
        f.path(f"M{cx - 21} {ry - 45}L{cx - 17} {ry - 41}H{cx + 17}L{cx + 21} {ry - 45}", "none", c("trim"), 1.2, f'opacity=".8" transform="rotate({a} {cx} {ry})"')
    f.arrows(cx, ry, 29.5, c("ink"))
    f.add(f'<circle cx="{cx}" cy="{ry}" r="21.5" fill="#000"/><circle cx="{cx}" cy="{ry}" r="19.8" fill="url(#gKey)" stroke="#fff" stroke-opacity=".14" stroke-width=".7"/>')
    f.text(cx, ry + .5, "ENT", 10.5, c("ink"), weight=700)
    f.ring_keys(cx, ry); f.key("ENT", cx - 21, ry - 21, 42, 42, "round")

    def cap(x, y, w, h):
        f.rect(x - 1, y - 1, w + 2, h + 2, 1.5, "#000")
        f.path(f"M{x} {y}H{x + w}L{x + w - 2.4} {y + h}H{x + 2.4}Z", "url(#gKey)", "#000", .5)
        f.path(f"M{x + .8} {y + .7}H{x + w - .8}", "none", "#fff", .7, 'opacity=".2"')
        f.path(f"M{x + 2.6} {y + h - 3.2}H{x + w - 2.6}", "none", "#000", .8, 'opacity=".55"')
    for k, x, y, fn, m in (("MODE", 87.5, 473.5, "DIGITAL", "MODE"), ("MENU", 87.5, 514, "LOW", "MENU"), ("AB", 251.7, 473.5, "DUAL", "A/B")):
        cap(x, y, 46, 30); f.two(x, y, 46, 30, fn, m); f.key(k, x, y, 46, 30, small=fn)
    cap(251.7, 514, 46, 30); f.fkey(251.7, 514, 46, 30); f.key("F", 251.7, 514, 46, 30, title="F (function); F then a key = its coloured legend. Hold F = key lock")
    for t, x, y in (("A", 79, 465), ("B", 79, 553), ("C", 306, 465), ("D", 306, 553)):
        f.rect(x - 6.5, y - 5.5, 13, 11, 2.6, c("ink", "black", 18)); f.text(x, y + .4, t, 9, c("deck"), weight=800, wide=1.15)
    for i, (k, let, fn, m) in enumerate(PAD):
        x, y = 87.5 + 70.4 * (i % 3), 566.5 + 33.3 * (i // 3)
        cap(x, y, 69, 31.6); f.legends(x, y, 69, 31.6, k, let, fn, m)
        f.key(k, x, y, 69, 31.6, sub=m, small="MrV" if k == "1" else fn, **({"letters": let} if let else {}))
    f.add('<circle cx="192" cy="614.5" r="1.6" fill="#fff" opacity=".35"/>')
    # speaker: honeycomb, clipped to the bowl under the keypad
    f.path(f"M72.5 718.5H{mir(72.5):g}", "none", "#000", 1.6)
    f.path(f"M72.5 719.8H{mir(72.5):g}", "none", "#fff", .7, 'opacity=".12"')
    f.add(f'<clipPath id="cSpk"><path d="M73 721H{mir(73):g}C{mir(80):g} 752 {mir(90):g} 774 {mir(108):g} 779Q{cx} 791 108 779C90 774 80 752 73 721Z"/></clipPath><g clip-path="url(#cSpk)">')
    for row in range(5):
        for col in range(-8, 9):
            hx, hy = cx + 14.9 * (col + (.5 if row % 2 else 0)), 726.6 + 13 * row
            pts = "L".join(f"{hx + 6.2 * math.sin(math.radians(60 * j)):.1f} {hy + 6.2 * math.cos(math.radians(60 * j)):.1f}" for j in range(6))
            f.path(f"M{pts}Z", "#030304", c("deck", "white", 13), .8)
    f.add("</g>")
    f.key("PTT", 10, 239, 22, 137, "side", hold=True); f.key("MONI", 10, 413, 22, 51, "side"); f.key("POWER", 353, 285, 22, 64, "side", hold=True)
    f.write((92.6, 228.5, 200, 150), (136.5, 156.5, 12, 5))


def d75():
    f = Face("d75"); c = f.c; f.defs(); cx = 193.6
    mir = lambda x: 2 * cx - x
    f.antenna(74, 80, 150); f.knobs(287, -2)
    f.path("M20 226L28 205H36V390H28L20 380V362L24 355V255L20 248Z", "url(#gKnob)", "#000", .8)
    for i in range(8):
        f.rect(20.5, 251 + 12.7 * i, 5, 4.4, 2, c("case", "white", 17), "#000", .4)
    f.side(21, 398, 66, 10); f.side(357, 283, 60, 10)
    core = (f"M61 147Q{cx} 138 {mir(61):g} 147L{mir(52):g} 159Q{mir(35):g} 168 {mir(33):g} 188V802Q{mir(37):g} 830 {mir(62):g} 830H62Q37 830 33 802V188Q35 168 52 159Z")
    f.path(core, "url(#gCase)", "#000", 1, 'filter="url(#fDrop)"'); f.path(core, "#fff", None, 1, 'filter="url(#fGrain)"'); f.path(core, "url(#gFall)")
    for m in (lambda x: x, mir):                              # the grey side rails
        rail = f"M{m(29):g} 190L{m(33):g} 187L{m(47):g} 204L{m(54):g} 214V762L{m(46):g} 772L{m(34):g} 785L{m(29):g} 783Z"
        f.path(rail, c("case", "white", 11), "#000", 1); f.path(rail, "#fff", None, 1, 'filter="url(#fGrain)"')
        f.path(f"M{m(48.5):g} 211V764", "none", "#000", .8, 'opacity=".4"'); f.path(f"M{m(31):g} 196V778", "none", "#fff", .9, 'opacity=".2"')
    front = f"M57.5 205Q58 176 87 172.5Q{cx} 164 {mir(87):g} 172.5Q{mir(58):g} 176 {mir(57.5):g} 205V774Q{mir(66):g} 800 {mir(92):g} 804Q{cx} 809 92 804Q66 800 57.5 774Z"
    f.path(front, c("deck", "black", 12), "#000", 1.6); f.path(front, "none", "#fff", .8, 'opacity=".15"')
    glass = f"M63 206Q66 183 90 180.5Q{cx} 172.5 {mir(90):g} 180.5Q{mir(66):g} 183 {mir(63):g} 206V417Q{mir(63):g} 420 {mir(66):g} 422L{mir(75):g} 428H75L66 422Q63 420 63 417Z"
    f.path(glass, "url(#gGlass)", "#000", 1.2); f.path(glass, "none", "#fff", .6, 'opacity=".14"')
    plate = f"M63 443Q63 440 66 438L76 433H{mir(76):g}L{mir(66):g} 438Q{mir(63):g} 440 {mir(63):g} 443V695Q{mir(63):g} 699 {mir(67):g} 701L{mir(82):g} 710H82L67 701Q63 699 63 695Z"
    f.path(plate, c("deck"), "#000", 1); f.path(plate, "url(#pDia)"); f.path(plate, "none", "#fff", .6, 'opacity=".1"')
    f.text(cx, 400, "TH-D75", 13, c("model"), weight=700, wide=1.22, spacing=.05)
    f.rect(138, 143, 13, 5.4, 1.4, "#05210c", "#000", .6)
    f.rect(91.6, 223, 204, 156, 4, "#000")
    f.rect(273, 443, 8, 13, 4, "#000", "#fff", .4); f.text(298, 449.6, "MIC", 8, c("ink", "black", 50), weight=500, spacing=.04)
    ry = 500
    oct_ = lambda r, k: "M" + "L".join(f"{cx + x * r:.1f} {ry + y * r:.1f}" for x, y in ((-k, -1), (k, -1), (1, -k), (1, k), (k, 1), (-k, 1), (-1, k), (-1, -k))) + "Z"
    f.path(oct_(51.5, .5), "#000", "#000", 1, 'stroke-linejoin="round"')
    f.path(oct_(47.6, .5), "url(#gRing)", "url(#gTrim)", 3.6, 'stroke-linejoin="round"')
    for a in (0, 90, 180, 270):
        f.path(f"M{cx + 17} {ry - 17}L{cx + 33.5} {ry - 33.5}", "none", "#000", 1.2, f'opacity=".7" transform="rotate({a} {cx} {ry})"')
        f.path(f"M{cx - 20} {ry - 43}L{cx - 15} {ry - 38.5}H{cx + 15}L{cx + 20} {ry - 43}", "none", "#000", 1, f'opacity=".6" transform="rotate({a} {cx} {ry})"')
    f.arrows(cx, ry, 29.5, c("fn"))
    f.rect(cx - 20.5, ry - 20.5, 41, 41, 9, "#000"); f.rect(cx - 18.3, ry - 18.3, 36.6, 36.6, 7.4, "url(#gKey)", c("key", "white", 22), .7)
    f.text(cx, ry + .5, "ENT", 10.5, c("ink"), weight=500)
    f.ring_keys(cx, ry); f.key("ENT", cx - 20, ry - 20, 40, 40, "rect")

    def cap(x, y, w, h):
        f.rect(x - 1.4, y - 1.4, w + 2.8, h + 2.8, 8, "#000"); f.rect(x, y, w, h, 6.8, "url(#gKey)", c("key", "white", 16), .7)
    for k, x, y, fn, m in (("MODE", 83.4, 467, "DIGITAL", "MODE"), ("MENU", 83.4, 508, "LOW", "MENU"), ("AB", 254.8, 467, "DUAL", "A/B")):
        cap(x, y, 49, 31); f.two(x, y, 49, 31, fn, m); f.key(k, x, y, 49, 31, small=fn)
    cap(254.8, 508, 49, 31); f.fkey(254.8, 508, 49, 31); f.key("F", 254.8, 508, 49, 31, title="F (function); F then a key = its coloured legend. Hold F = key lock")
    for t, x, y in (("A", 73, 483.5), ("B", 73, 524.5), ("C", 314.2, 483.5), ("D", 314.2, 524.5)):
        f.text(x, y, t, 12, c("ink", "black", 48), weight=500)
    for i, (k, let, fn, m) in enumerate(PAD):
        x, y = 83.2 + 77 * (i % 3), 562 + 33.4 * (i // 3)
        cap(x, y, 67.4, 31); f.legends(x, y, 67.4, 31, k, let, fn, m)
        f.key(k, x, y, 67.4, 31, sub=m, small="MrV" if k == "1" else fn, **({"letters": let} if let else {}))
    f.add(f'<circle cx="{cx}" cy="611" r="1.4" fill="#fff" opacity=".3"/>')
    for y in (714, 739, 764.5):                               # three speaker bars with triangular openings
        f.path(f"M83 {y}H{mir(83):g}Q{mir(81.5):g} {y} {mir(81.5):g} {y + 2}V{y + 8}L{mir(95):g} {y + 16.5}H95L81.5 {y + 8}V{y + 2}Q81.5 {y} 83 {y}Z", c("deck", "white", 5), "#000", 1)
        for j in range(11):
            x0 = 84.5 + 20.1 * j; up = j % 2
            if j == 0: d = f"M85 {y + 2.6}H102L97 {y + 13.6}H95L85 {y + 7.5}Z"
            elif j == 10: d = f"M{mir(85):g} {y + 2.6}H{mir(102):g}L{mir(97):g} {y + 13.6}H{mir(95):g}L{mir(85):g} {y + 7.5}Z"
            elif up: d = f"M{x0 + 6} {y + 2.6}H{x0 + 14}L{x0 + 20} {y + 13.6}H{x0}Z"
            else: d = f"M{x0} {y + 2.6}H{x0 + 20}L{x0 + 14} {y + 13.6}H{x0 + 6}Z"
            f.path(d, "#020203", None, 1, 'stroke-linejoin="round"')
    f.path(f"M92 806L80 828M{mir(92):g} 806L{mir(80):g} 828", "none", "#000", 1, 'opacity=".5"')
    f.key("PTT", 13, 205, 22, 180, "side", hold=True); f.key("MONI", 13, 396, 22, 70, "side"); f.key("POWER", 354, 281, 22, 64, "side", hold=True)
    f.write((93.6, 226, 200, 150), (138.5, 143.4, 12, 4.6))


if __name__ == "__main__":
    HERE.mkdir(exist_ok=True); d74(); d75(); print("wrote", *sorted(p.name for p in HERE.iterdir()))
