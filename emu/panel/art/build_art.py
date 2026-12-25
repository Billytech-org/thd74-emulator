#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Draw the panel's built-in front-panel art and its layout file.

    python3 emu/panel/art/build_art.py        writes emu/panel/art/panel.svg and emu/panel/art/layout.json

The art is our own drawing: a matte black handheld in the TH-D74's front layout (antenna top left, knob top
right, LCD, the MODE / MENU - cursor ring - A/B / F block, the 3 x 4 keypad, the speaker grille at the bottom)
with orange and teal accent lines, circuit traces and screw heads. It carries no text, logos or photos: every label, the LCD and every key's hit
area come from layout.json and are drawn by the page (static/panel.js). A custom skin replaces panel.svg with
any PNG/SVG of the same size (or a new size, with layout.json edited to match); see art/README.md and
docs/PANEL.md.
"""
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
W, H = 600, 1180
ORANGE, TEAL = "#f97316", "#2dd4bf"
BODY = (70, 120, 460, 1030)                       # x, y, w, h
LCD = (108, 190, 384, 288)                         # 240x180 at 1.6 (4:3), upper part of the face

# The TH-D74's front, top to bottom: antenna (top left) and knob (top right) on the top edge, a small LED at the
# top left of the face, the LCD with MIC under its lower right corner, the control block (MODE / MENU left of the
# 4-way cursor ring with ENT in its centre, A/B / F right of it), the 3 x 4 keypad, the speaker grille at the
# bottom. PTT and MONI on the left side, the power key on the right side.
#
# key name, shape, x, y, w, h, label, extra fields (sub = main function, small = second function, reached
# with F, letters = the multi-tap letters under a digit)
RING = (300, 610, 80)                              # cursor ring centre and radius
KEYS = [
    ("PTT", "side", 36, 330, 36, 190, "PTT", {}),
    ("MONI", "side", 36, 544, 36, 66, "MONI", {}),
    ("POWER", "side", 528, 330, 36, 80, "\u23fb", {}),
    ("MODE", "rect", 96, 546, 112, 52, "MODE", {"small": "DIGITAL"}),
    ("MENU", "rect", 96, 622, 112, 52, "MENU", {"small": "LOW"}),
    ("AB", "rect", 392, 546, 112, 52, "A/B", {"small": "DUAL"}),
    ("F", "rect", 392, 622, 112, 52, "F", {"lock": True}),
    ("UP", "arrow", 268, 534, 64, 42, "\u25b2", {}),
    ("DOWN", "arrow", 268, 644, 64, 42, "\u25bc", {}),
    ("LEFT", "arrow", 224, 578, 42, 64, "\u25c0", {}),
    ("RIGHT", "arrow", 334, 578, 42, 64, "\u25b6", {}),
    ("ENT", "round", 268, 578, 64, 64, "ENT", {}),
]
# digit, letters, second function (F), main function
PAD = [("1", "@", "MrV", "VFO"), ("2", "ABC", "M.IN", "MR"), ("3", "DEF", "C.IN", "CALL"),
       ("4", "GHI", "NEW", "MSG"), ("5", "JKL", "APRS", "LIST"), ("6", "MNO", "OBJ", "BCN"),
       ("7", "PQRS", "SHIFT", "REV"), ("8", "TUV", "T.SEL", "TONE"), ("9", "WXYZ", "ATT", "PF1"),
       ("STAR", "", "FINE", "MHz"), ("0", "", "POS", "MARK"), ("HASH", "", "STEP", "PF2")]
PAD_X, PAD_Y, PAD_W, PAD_H, PAD_GX, PAD_GY = 90, 712, 132, 60, 12, 12
for i, (k, letters, small, sub) in enumerate(PAD):
    r, c = divmod(i, 3)
    extra = {"sub": sub, "small": small}
    if letters:
        extra["letters"] = letters
    KEYS.append((k, "rect", PAD_X + c * (PAD_W + PAD_GX), PAD_Y + r * (PAD_H + PAD_GY), PAD_W, PAD_H,
                 {"STAR": "\u2217", "HASH": "#"}.get(k, k), extra))
GRILLE = (128, 1004, 344, 78)                      # speaker grille, below the keypad
KNOB = (372, 16, 112, 106)                         # the large knob on the top, right
ENC = (400, 2, 56, 46)                             # the tuning knob (encoder), on top of the volume knob
LED = (140, 160, 5)                                # small LED at the top left of the face
DIM = "#9aa4b1"
LABELS = [
    {"text": "FRANKEN-VERTER", "x": 300, "y": 160, "size": 19, "color": ORANGE, "weight": 800, "spacing": 0.22},
    {"text": "MIC", "x": 476, "y": 506, "size": 10, "color": DIM, "weight": 700, "spacing": 0.2},
    {"text": "A", "x": 86, "y": 538, "size": 11, "color": DIM, "weight": 700},
    {"text": "B", "x": 86, "y": 684, "size": 11, "color": DIM, "weight": 700},
    {"text": "C", "x": 514, "y": 538, "size": 11, "color": DIM, "weight": 700},
    {"text": "D", "x": 514, "y": 684, "size": 11, "color": DIM, "weight": 700},
    {"text": "BILLY-O-MATIC  \u00b7  EMULATOR", "x": 300, "y": 1112, "size": 11, "color": TEAL, "weight": 700,
     "spacing": 0.3},
    {"text": "VOL", "x": 428, "y": 9, "size": 11, "color": DIM, "weight": 700, "spacing": 0.2},
]


def f(v):
    return f"{v:g}"


def rrect(x, y, w, h, r, **a):
    attrs = " ".join(f'{k.replace("_", "-")}="{v}"' for k, v in a.items())
    return f'<rect x="{f(x)}" y="{f(y)}" width="{f(w)}" height="{f(h)}" rx="{f(r)}" {attrs}/>'


def screw(cx, cy, r=8.5):
    hexpts = " ".join(f"{cx + 3.6 * c:.1f},{cy + 3.6 * s:.1f}" for c, s in
                      ((1, 0), (.5, .866), (-.5, .866), (-1, 0), (-.5, -.866), (.5, -.866)))
    return (f'<g class="screw"><circle cx="{cx}" cy="{cy}" r="{r + 2}" fill="#07080a"/>'
            f'<circle cx="{cx}" cy="{cy}" r="{r}" fill="url(#metal)" stroke="#3a3f46" stroke-width="0.8"/>'
            f'<polygon points="{hexpts}" fill="#15181c"/></g>')


def bolt(x, y, s=1.0, color=ORANGE):
    """A small lightning bolt."""
    pts = [(6, 0), (0, 11), (5, 11), (2, 20), (10, 7), (5, 7), (8, 0)]
    return (f'<polygon points="{" ".join(f"{x + px * s:.1f},{y + py * s:.1f}" for px, py in pts)}" '
            f'fill="{color}" opacity="0.9"/>')


def trace(points, color, width=1.6, vias=True, opacity=0.55):
    d = "M" + " L".join(f"{f(x)},{f(y)}" for x, y in points)
    out = f'<path d="{d}" fill="none" stroke="{color}" stroke-width="{width}" stroke-linejoin="round" ' \
          f'stroke-linecap="round" opacity="{opacity}"/>'
    if vias:
        for x, y in (points[0], points[-1]):
            out += (f'<circle cx="{f(x)}" cy="{f(y)}" r="3.2" fill="#0d0f12" stroke="{color}" stroke-width="1.4" '
                    f'opacity="{opacity + 0.2:.2f}"/>')
    return out


def svg():
    bx, by, bw, bh = BODY
    lx, ly, lw, lh = LCD
    o = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}">',
         "<!-- SPDX-License-Identifier: MIT. Original drawing for the TH-D74 emulator panel (build_art.py). "
         "No text, logos or photos: labels and keys come from layout.json. -->",
         """<defs>
  <linearGradient id="body" x1="0" y1="0" x2="1" y2="1">
    <stop offset="0" stop-color="#1c1f23"/><stop offset=".45" stop-color="#121417"/>
    <stop offset="1" stop-color="#0a0b0d"/></linearGradient>
  <linearGradient id="rim" x1="0" y1="0" x2="0" y2="1">
    <stop offset="0" stop-color="#3b4048"/><stop offset=".5" stop-color="#1b1e22"/>
    <stop offset="1" stop-color="#2a2e34"/></linearGradient>
  <linearGradient id="cap" x1="0" y1="0" x2="0" y2="1">
    <stop offset="0" stop-color="#2a2e34"/><stop offset=".55" stop-color="#1a1d21"/>
    <stop offset="1" stop-color="#121417"/></linearGradient>
  <linearGradient id="side" x1="0" y1="0" x2="1" y2="0">
    <stop offset="0" stop-color="#0e1012"/><stop offset=".5" stop-color="#262a30"/>
    <stop offset="1" stop-color="#121417"/></linearGradient>
  <radialGradient id="metal" cx=".35" cy=".3" r=".8">
    <stop offset="0" stop-color="#9aa1aa"/><stop offset=".5" stop-color="#555b63"/>
    <stop offset="1" stop-color="#2a2d32"/></radialGradient>
  <radialGradient id="ring" cx=".5" cy=".4" r=".6">
    <stop offset="0" stop-color="#24282d"/><stop offset="1" stop-color="#121417"/></radialGradient>
  <linearGradient id="knob" x1="0" y1="0" x2="1" y2="0">
    <stop offset="0" stop-color="#0c0d0f"/><stop offset=".35" stop-color="#2c3036"/>
    <stop offset=".6" stop-color="#1a1d21"/><stop offset="1" stop-color="#0a0b0d"/></linearGradient>
  <filter id="matte" x="0" y="0" width="100%" height="100%">
    <feTurbulence type="fractalNoise" baseFrequency=".85" numOctaves="2" seed="7" result="n"/>
    <feColorMatrix in="n" type="matrix" values="0 0 0 0 1  0 0 0 0 1  0 0 0 0 1  0 0 0 .06 0"/>
    <feComposite in2="SourceGraphic" operator="in"/></filter>
  <filter id="glow" x="-20%" y="-20%" width="140%" height="140%">
    <feGaussianBlur stdDeviation="2.2" result="b"/><feMerge><feMergeNode in="b"/><feMergeNode in="SourceGraphic"/>
    </feMerge></filter>
  <filter id="drop" x="-10%" y="-10%" width="120%" height="120%">
    <feDropShadow dx="0" dy="8" stdDeviation="10" flood-color="#000" flood-opacity=".6"/></filter>
</defs>"""]
    # antenna (top left) and the large knob (top right), behind the body
    o.append(rrect(132, 0, 64, 132, 14, fill="url(#knob)", stroke="#2a2e34"))
    for y in range(14, 120, 12):
        o.append(f'<line x1="136" y1="{y}" x2="192" y2="{y}" stroke="#07080a" stroke-width="2" opacity=".7"/>')
    o.append(rrect(122, 104, 84, 26, 6, fill="url(#rim)"))
    kx, ky, kw, kh = KNOB
    o.append(rrect(kx, ky, kw, kh, 14, fill="url(#knob)", stroke="#2a2e34"))
    for x in range(kx + 8, kx + kw - 4, 7):
        o.append(f'<line x1="{x}" y1="{ky + 6}" x2="{x}" y2="{ky + kh - 6}" stroke="#07080a" stroke-width="2"/>')
    o.append(f'<line x1="{kx + kw / 2}" y1="{ky + 4}" x2="{kx + kw / 2}" y2="{ky + 30}" stroke="{ORANGE}" '
             f'stroke-width="3" stroke-linecap="round"/>')
    o.append(rrect(kx - 8, ky + kh - 6, kw + 16, 22, 6, fill="url(#rim)"))
    ex, ey, ew, eh = ENC                            # the tuning knob, a smaller cap standing on the volume knob
    o.append(rrect(ex, ey, ew, eh, 10, fill="url(#knob)", stroke="#3a3f47"))
    for x in range(ex + 6, ex + ew - 3, 5):
        o.append(f'<line x1="{x}" y1="{ey + 4}" x2="{x}" y2="{ey + eh - 4}" stroke="#07080a" stroke-width="1.5"/>')
    # side keys (behind the body edge)
    for k, shape, x, y, w, h, *_ in KEYS:
        if shape == "side":
            o.append(rrect(x, y, w, h, 10, fill="url(#side)", stroke="#30353c", stroke_width="1"))
            o.append(f'<line x1="{x + w / 2}" y1="{y + 12}" x2="{x + w / 2}" y2="{y + h - 12}" stroke="#07080a" '
                     f'stroke-width="2" opacity=".6"/>')
    # body
    o.append(f'<g filter="url(#drop)">{rrect(bx, by, bw, bh, 46, fill="url(#rim)")}</g>')
    o.append(rrect(bx + 4, by + 4, bw - 8, bh - 8, 42, fill="url(#body)"))
    o.append(rrect(bx + 4, by + 4, bw - 8, bh - 8, 42, fill="#fff", filter="url(#matte)"))
    # accent lines: orange top sweep, teal bottom sweep, thin side lines
    o.append(f'<path d="M{bx + 40},{by + 18} H{bx + bw - 40}" stroke="{ORANGE}" stroke-width="2.4" '
             f'stroke-linecap="round" filter="url(#glow)" opacity=".9"/>')
    o.append(f'<path d="M{bx + 60},{by + bh - 18} H{bx + bw - 60}" stroke="{TEAL}" stroke-width="2.4" '
             f'stroke-linecap="round" filter="url(#glow)" opacity=".85"/>')
    o.append(f'<path d="M{bx + 10},{by + 120} V{by + bh - 140}" stroke="{TEAL}" stroke-width="1.2" opacity=".3"/>')
    o.append(f'<path d="M{bx + bw - 10},{by + 120} V{by + bh - 140}" stroke="{ORANGE}" stroke-width="1.2" '
             f'opacity=".3"/>')
    # LED (top left of the face): the page lights it (layout "led")
    ex, ey, er = LED
    o.append(f'<circle cx="{ex}" cy="{ey}" r="{er + 2.5}" fill="#050607" stroke="#2a2e34" stroke-width="1"/>')
    o.append(f'<circle cx="{ex}" cy="{ey}" r="{er}" fill="#2a1414"/>')
    o.append(f'<circle cx="{ex - 1.5}" cy="{ey - 1.5}" r="1.4" fill="#fff" opacity=".25"/>')
    # circuit traces, beside the LCD and around the keypad
    lx, ly, lw, lh = LCD
    o.append(trace([(84, 200), (84, 250), (80, 256), (80, 420), (84, 426), (84, 470)], TEAL))
    o.append(trace([(516, 200), (516, 246), (520, 252), (520, 400), (516, 406), (516, 470)], ORANGE))
    o.append(trace([(104, 1094), (180, 1094), (190, 1086), (240, 1086)], TEAL, 1.3))
    o.append(trace([(496, 1094), (420, 1094), (410, 1086), (360, 1086)], ORANGE, 1.3))
    # LCD bezel: recess, orange frame, teal inner line
    o.append(rrect(lx - 18, ly - 16, lw + 36, lh + 32, 16, fill="#050607", stroke="#2a2e34", stroke_width="1.5"))
    o.append(rrect(lx - 11, ly - 9, lw + 22, lh + 18, 10, fill="none", stroke=ORANGE, stroke_width="1.6",
                   opacity=".85"))
    o.append(rrect(lx - 4, ly - 3, lw + 8, lh + 6, 5, fill="#000", stroke=TEAL, stroke_width=".8", opacity=".9"))
    # microphone hole, under the LCD's lower right corner (the page writes MIC next to it)
    o.append(f'<circle cx="452" cy="506" r="4" fill="#020203" stroke="#30353c" stroke-width="1"/>')
    # cursor ring
    rx, ry, rr = RING
    o.append(f'<circle cx="{rx}" cy="{ry}" r="{rr + 6}" fill="#07080a"/>')
    o.append(f'<circle cx="{rx}" cy="{ry}" r="{rr}" fill="url(#ring)" stroke="#30353c" stroke-width="1.2"/>')
    o.append(f'<circle cx="{rx}" cy="{ry}" r="{rr - 4}" fill="none" stroke="{TEAL}" stroke-width=".8" '
             f'opacity=".45"/>')
    for a in (45, 135, 225, 315):
        o.append(f'<line x1="{rx}" y1="{ry}" x2="{rx + rr}" y2="{ry}" stroke="#07080a" stroke-width="2" '
                 f'transform="rotate({a} {rx} {ry})"/>')
    # key caps
    for k, shape, x, y, w, h, label, extra in KEYS:
        if shape == "rect":
            o.append(rrect(x - 3, y - 3, w + 6, h + 6, 12, fill="#07080a"))
            o.append(rrect(x, y, w, h, 10, fill="url(#cap)", stroke="#30353c", stroke_width="1"))
            o.append(f'<path d="M{x + 10},{y + 2.5} H{x + w - 10}" stroke="#4a5058" stroke-width="1" '
                     f'opacity=".6"/>')
            if extra.get("lock"):                  # key-lock symbol above the F
                cx, cy = x + w / 2, y + 13
                o.append(f'<path d="M{cx - 3.2},{cy - 1} V{cy - 3.6} a3.2,3.2 0 0 1 6.4,0 V{cy - 1}" fill="none" '
                         f'stroke="#c47a45" stroke-width="1.4"/>')
                o.append(rrect(cx - 5, cy - 1.5, 10, 8, 1.5, fill="#c47a45"))
        elif shape == "round":
            cx, cy, r = x + w / 2, y + h / 2, w / 2
            o.append(f'<circle cx="{cx}" cy="{cy}" r="{r + 4}" fill="#07080a"/>')
            o.append(f'<circle cx="{cx}" cy="{cy}" r="{r}" fill="url(#cap)" stroke="{ORANGE}" stroke-width="1.2" '
                     f'stroke-opacity=".7"/>')
    # speaker grille, below the keypad
    gx, gy, gw, gh = GRILLE
    o.append(rrect(gx, gy, gw, gh, 18, fill="#08090b", stroke="#24282d"))
    rows = list(range(gy + 11, gy + gh - 8, 10))
    for i, y in enumerate(rows):
        inset = 18 if i in (0, len(rows) - 1) else 8
        o.append(rrect(gx + inset + 6, y, gw - 2 * inset - 12, 4, 2, fill="#1d2025"))
    o.append(bolt(98, gy + gh / 2 - 11, 1.1))
    o.append(bolt(490, gy + gh / 2 - 11, 1.1, TEAL))
    # screws
    for cx, cy in ((bx + 34, by + 34), (bx + bw - 34, by + 34), (bx + 34, by + bh - 40), (bx + bw - 34, by + bh - 40)):
        o.append(screw(cx, cy, 8.5))
    o.append("</svg>")
    return "\n".join(o) + "\n"


def layout():
    keys = []
    for k, shape, x, y, w, h, label, extra in KEYS:
        e = {"key": k, "x": x, "y": y, "w": w, "h": h, "shape": shape, "label": label}
        for f_ in ("letters", "small", "sub"):
            if extra.get(f_):
                e[f_] = extra[f_]
        if k in ("PTT", "POWER"):
            e["hold"] = True
        if k == "F":
            e["title"] = "F (function); F then a key = its small label. Hold F = key lock"
        keys.append(e)
    kx, ky, kw, kh = KNOB
    return {
        "_comment": "Panel skin layout, in the art's pixel coordinates. art: the image (PNG/SVG/JPG/WebP in this "
                    "folder). lcd: where the live 240x180 LCD goes. keys: hit areas (key = name from panel.py KEYS, "
                    "plus PTT/POWER; shape rect/round/arrow/side only changes the press highlight; label, letters, "
                    "small = second function, sub = main function). knob: the volume knob (ADC CH3, 0-200). encoder: the "
                    "tuning knob (GP6[10]/GP6[11], one detent per wheel notch). led: "
                    "lit while transmitting. labels: text the page draws on top. Generated by build_art.py.",
        "_license": "SPDX-License-Identifier: MIT",
        "art": "panel.svg", "width": W, "height": H,
        "lcd": {"x": LCD[0], "y": LCD[1], "w": LCD[2], "h": LCD[3]},
        "keys": keys,
        "knob": {"x": kx, "y": ky, "w": kw, "h": kh, "min": 0, "max": 200, "value": 128},
        "encoder": {"x": ENC[0], "y": ENC[1], "w": ENC[2], "h": ENC[3]},
        "led": {"x": LED[0] - LED[2], "y": LED[1] - LED[2], "w": 2 * LED[2], "h": 2 * LED[2]},
        "labels": LABELS,
        "colors": {"label": "#fb923c", "sub": ORANGE, "small": "#d08a5c", "letters": "#c98a60", "press": TEAL},
    }


def main():
    (HERE / "panel.svg").write_text(svg())
    (HERE / "layout.json").write_text(json.dumps(layout(), indent=1) + "\n")
    print("wrote", HERE / "panel.svg", HERE / "layout.json")


if __name__ == "__main__":
    main()
