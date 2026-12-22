#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Draw the panel's built-in front-panel art and its layout file.

    python3 emu/panel/art/build_art.py        writes emu/panel/art/panel.svg and emu/panel/art/layout.json

The art is our own drawing: a matte black handheld in the TH-D74's key layout with orange and teal accent lines,
circuit traces and screw heads. It carries no text, logos or photos: every label, the LCD and every key's hit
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
LCD = (108, 302, 384, 288)                         # 240x180 at 1.6

# key name, shape, x, y, w, h, label, sub-label
KEYS = [
    ("PTT", "side", 36, 360, 36, 200, "PTT", ""),
    ("MONI", "side", 36, 584, 36, 70, "MONI", ""),
    ("POWER", "side", 528, 360, 36, 80, "⏻", ""),
    ("AB", "rect", 98, 646, 96, 48, "A/B", ""),
    ("MENU", "rect", 98, 712, 96, 48, "MENU", ""),
    ("F", "rect", 406, 646, 96, 48, "F", ""),
    ("MODE", "rect", 406, 712, 96, 48, "MODE", ""),
    ("UP", "arrow", 268, 630, 64, 46, "▲", ""),
    ("DOWN", "arrow", 268, 730, 64, 46, "▼", ""),
    ("LEFT", "arrow", 216, 680, 48, 46, "◀", ""),
    ("RIGHT", "arrow", 336, 680, 48, 46, "▶", ""),
    ("ENT", "round", 266, 669, 68, 68, "ENT", ""),
]
PAD = [("1", "VFO"), ("2", "MR"), ("3", "CALL"), ("4", "MSG"), ("5", "LIST"), ("6", "BCN"),
       ("7", "REV"), ("8", "TONE"), ("9", "PF1"), ("STAR", "MHz"), ("0", "MARK"), ("HASH", "PF2")]
PAD_X, PAD_Y, PAD_W, PAD_H, PAD_GX, PAD_GY = 104, 806, 116, 56, 22, 16
for i, (k, sub) in enumerate(PAD):
    r, c = divmod(i, 3)
    KEYS.append((k, "rect", PAD_X + c * (PAD_W + PAD_GX), PAD_Y + r * (PAD_H + PAD_GY), PAD_W, PAD_H,
                 {"STAR": "∗", "HASH": "#"}.get(k, k), sub))
RING = (300, 703, 84)                              # cursor ring centre and radius
KNOB = (372, 34, 92, 90)                           # volume knob on the top
LABELS = [
    {"text": "FRANKEN-VERTER", "x": 300, "y": 274, "size": 19, "color": ORANGE, "weight": 800, "spacing": 0.22},
    {"text": "BILLY-O-MATIC  ·  EMULATOR", "x": 300, "y": 1118, "size": 11, "color": TEAL, "weight": 700,
     "spacing": 0.3},
    {"text": "VOL", "x": 418, "y": 20, "size": 11, "color": "#9aa4b1", "weight": 700, "spacing": 0.2},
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
    # antenna and top knob (behind the body)
    o.append(rrect(132, 0, 64, 132, 14, fill="url(#knob)", stroke="#2a2e34"))
    for y in range(14, 120, 12):
        o.append(f'<line x1="136" y1="{y}" x2="192" y2="{y}" stroke="#07080a" stroke-width="2" opacity=".7"/>')
    o.append(rrect(122, 104, 84, 26, 6, fill="url(#rim)"))
    kx, ky, kw, kh = KNOB
    o.append(rrect(kx, ky, kw, kh, 12, fill="url(#knob)", stroke="#2a2e34"))
    for x in range(kx + 8, kx + kw - 4, 7):
        o.append(f'<line x1="{x}" y1="{ky + 6}" x2="{x}" y2="{ky + kh - 6}" stroke="#07080a" stroke-width="2"/>')
    o.append(f'<line x1="{kx + kw / 2}" y1="{ky + 4}" x2="{kx + kw / 2}" y2="{ky + 28}" stroke="{ORANGE}" '
             f'stroke-width="3" stroke-linecap="round"/>')
    o.append(rrect(kx - 8, ky + kh - 6, kw + 16, 22, 6, fill="url(#rim)"))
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
    # accent lines: orange top sweep, teal bottom sweep
    o.append(f'<path d="M{bx + 40},{by + 18} H{bx + bw - 40}" stroke="{ORANGE}" stroke-width="2.4" '
             f'stroke-linecap="round" filter="url(#glow)" opacity=".9"/>')
    o.append(f'<path d="M{bx + 60},{by + bh - 18} H{bx + bw - 60}" stroke="{TEAL}" stroke-width="2.4" '
             f'stroke-linecap="round" filter="url(#glow)" opacity=".85"/>')
    o.append(f'<path d="M{bx + 14},{by + 120} V{by + bh - 140}" stroke="{TEAL}" stroke-width="1.2" opacity=".35"/>')
    o.append(f'<path d="M{bx + bw - 14},{by + 120} V{by + bh - 140}" stroke="{ORANGE}" stroke-width="1.2" '
             f'opacity=".35"/>')
    # speaker grille
    o.append(rrect(150, 148, 300, 96, 18, fill="#08090b", stroke="#24282d"))
    for i, y in enumerate(range(160, 236, 10)):
        inset = 18 if i in (0, 7) else 8
        o.append(rrect(150 + inset + 6, y, 300 - 2 * inset - 12, 4, 2, fill="#1d2025"))
    o.append(bolt(118, 186, 1.1))
    o.append(bolt(468, 186, 1.1, TEAL))
    # circuit traces
    o.append(trace([(92, 260), (92, 300), (84, 308), (84, 560), (92, 568), (92, 612)], TEAL))
    o.append(trace([(508, 260), (508, 296), (516, 304), (516, 520), (508, 528), (508, 612)], ORANGE))
    o.append(trace([(150, 196), (130, 196), (120, 206), (120, 250)], ORANGE, 1.3))
    o.append(trace([(450, 210), (472, 210), (480, 218), (480, 252)], TEAL, 1.3))
    o.append(trace([(92, 620), (92, 790), (100, 798), (200, 798)], ORANGE, 1.3, opacity=0.4))
    o.append(trace([(508, 620), (508, 784), (500, 792), (400, 792)], TEAL, 1.3, opacity=0.4))
    o.append(trace([(104, 1096), (180, 1096), (190, 1086), (250, 1086)], TEAL, 1.3))
    o.append(trace([(496, 1096), (420, 1096), (410, 1086), (350, 1086)], ORANGE, 1.3))
    o.append(trace([(250, 1086), (350, 1086)], "#3a3f46", 1.0, vias=False, opacity=0.8))
    # LCD bezel: recess, orange frame, teal inner line, corner screws
    o.append(rrect(lx - 18, ly - 16, lw + 36, lh + 32, 16, fill="#050607", stroke="#2a2e34", stroke_width="1.5"))
    o.append(rrect(lx - 11, ly - 9, lw + 22, lh + 18, 10, fill="none", stroke=ORANGE, stroke_width="1.6",
                   opacity=".85"))
    o.append(rrect(lx - 4, ly - 3, lw + 8, lh + 6, 5, fill="#000", stroke=TEAL, stroke_width=".8", opacity=".9"))
    for cx, cy in ((lx - 4, ly - 26), (lx + lw + 4, ly - 26)):
        o.append(f'<circle cx="{cx}" cy="{cy}" r="2.5" fill="{ORANGE}" opacity=".8"/>')
    # key wells and caps
    rx, ry, rr = RING
    o.append(f'<circle cx="{rx}" cy="{ry}" r="{rr + 6}" fill="#07080a"/>')
    o.append(f'<circle cx="{rx}" cy="{ry}" r="{rr}" fill="url(#ring)" stroke="#30353c" stroke-width="1.2"/>')
    o.append(f'<circle cx="{rx}" cy="{ry}" r="{rr - 4}" fill="none" stroke="{TEAL}" stroke-width=".8" '
             f'opacity=".45"/>')
    for a in (45, 135, 225, 315):
        o.append(f'<line x1="{rx}" y1="{ry}" x2="{rx + rr}" y2="{ry}" stroke="#07080a" stroke-width="2" '
                 f'transform="rotate({a} {rx} {ry})"/>')
    for k, shape, x, y, w, h, *_ in KEYS:
        if shape == "rect":
            o.append(rrect(x - 3, y - 3, w + 6, h + 6, 12, fill="#07080a"))
            o.append(rrect(x, y, w, h, 10, fill="url(#cap)", stroke="#30353c", stroke_width="1"))
            o.append(f'<path d="M{x + 10},{y + 2.5} H{x + w - 10}" stroke="#4a5058" stroke-width="1" '
                     f'opacity=".6"/>')
        elif shape == "round":
            cx, cy, r = x + w / 2, y + h / 2, w / 2
            o.append(f'<circle cx="{cx}" cy="{cy}" r="{r + 4}" fill="#07080a"/>')
            o.append(f'<circle cx="{cx}" cy="{cy}" r="{r}" fill="url(#cap)" stroke="{ORANGE}" stroke-width="1.2" '
                     f'stroke-opacity=".7"/>')
    # screws
    for cx, cy in ((bx + 34, by + 34), (bx + bw - 34, by + 34), (bx + 34, by + bh - 40), (bx + bw - 34, by + bh - 40),
                   (lx - 2, ly + lh + 30), (lx + lw + 2, ly + lh + 30)):
        o.append(screw(cx, cy, 7.5 if cy > ly + lh else 8.5))
    o.append("</svg>")
    return "\n".join(o) + "\n"


def layout():
    keys = []
    for k, shape, x, y, w, h, label, sub in KEYS:
        e = {"key": k, "x": x, "y": y, "w": w, "h": h, "shape": shape, "label": label}
        if sub:
            e["sub"] = sub
        if k in ("PTT", "POWER"):
            e["hold"] = True
        keys.append(e)
    kx, ky, kw, kh = KNOB
    return {
        "_comment": "Panel skin layout, in the art's pixel coordinates. art: the image (PNG/SVG/JPG/WebP in this "
                    "folder). lcd: where the live 240x180 LCD goes. keys: hit areas (key = name from panel.py KEYS, "
                    "plus PTT/POWER; shape rect/round/arrow/side only changes the press highlight). knob: the volume "
                    "knob (ADC CH3, 0-200). labels: text the page draws on top. Generated by build_art.py.",
        "_license": "SPDX-License-Identifier: MIT",
        "art": "panel.svg", "width": W, "height": H,
        "lcd": {"x": LCD[0], "y": LCD[1], "w": LCD[2], "h": LCD[3]},
        "keys": keys,
        "knob": {"x": kx, "y": ky, "w": kw, "h": kh, "min": 0, "max": 200, "value": 128},
        "labels": LABELS,
        "colors": {"label": "#e6ebf1", "sub": "#f97316", "press": TEAL},
    }


def main():
    (HERE / "panel.svg").write_text(svg())
    (HERE / "layout.json").write_text(json.dumps(layout(), indent=1) + "\n")
    print("wrote", HERE / "panel.svg", HERE / "layout.json")


if __name__ == "__main__":
    main()
