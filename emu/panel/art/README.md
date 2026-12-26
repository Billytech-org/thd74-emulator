<!-- SPDX-License-Identifier: MIT -->
# Panel artwork (skin hook)

The front panel page draws the radio from the files in this folder (or the folder given with
`panel.py --art DIR`; files missing there come from this one):

* `layout.json`: the art image's name and size, where the live LCD goes, every key's hit area and label,
  the volume knob, free labels and colours. Coordinates are pixels of the art image.
* `panel.svg`: the built-in art, our own drawing (no text, logos or photos).
* `build_art.py`: draws `panel.svg` and writes `layout.json` from the same coordinates. Run it after changing it.
* `theme.css`, `panel.js`: loaded after the page's own CSS and script, for restyling or extra behaviour.

## Faces and themes

* `build_faces.py` draws the lifelike faces `faces/d74.svg` and `faces/d75.svg` (with their layouts): our own vector drawings, measured
  proportions, no photo and no maker's logo. Every colour is a CSS variable (`--case --glass --deck --key --ink --fn --trim --model --mark`).
* `faces/themes.json` lists the themes: a face plus colours. "FrankenVerter" is the original `panel.svg` face. Add a theme by adding a line.
* The page has a theme list and a **Colours** button (own colours, kept in the browser per radio). Changing them never touches the running radio.

To use your own art: make an image of the front panel **without any text** (keys as blank caps), drop it here,
set `"art"`, `"width"` and `"height"` in `layout.json`, and move the `lcd`, `keys` and `knob` rectangles onto
your drawing. The page overlays the labels and the click areas. Field reference: [docs/PANEL.md](../../../docs/PANEL.md).
No manufacturer logos or product photos in a skin you publish.
