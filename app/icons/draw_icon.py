#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Draws the app icon: a USB stick in metal lit from above, an arrow down and three rows of a list in light in its dark tray. Writes
tidystick.svg and the drawings of 16, 22, 24 and 32 px beside itself, which are never edited by hand: `python3 -I draw_icon.py`, then
tools/icon_pngs.py.

The big drawing stands on 128 units, a drawing of a size on that size's pixels, where a gradient becomes a light row, a flat body and a
shade row. Plain shapes and gradients only, no filter.
"""
from dataclasses import dataclass
from pathlib import Path

HEAD = "<!-- SPDX-FileCopyrightText: 2026 Marek Cupak -->\n<!-- SPDX-License-Identifier: GPL-3.0-or-later -->\n<!-- Written by draw_icon.py beside this file. -->\n"
UNITS = 128  # the big drawing's side
RIM = 3  # a metal part's dark edge and the lip inside it, in units


@dataclass(frozen=True)
class Tones:
    """A part's colours from top to bottom, and the dark edge around it."""
    top: str
    middle: str
    bottom: str
    edge: str = ""


@dataclass(frozen=True)
class Small:
    """A small size's places in pixels: each box is x, y, width, height."""
    plug: tuple
    hole_columns: tuple
    hole: tuple  # y, width, height
    body: tuple
    corner: int  # how many steps the body's corner is cut
    frame: int  # the metal around the tray
    shaft: tuple
    head_rows: tuple  # the arrow head's rows from the top: y, height, half width
    row_places: tuple  # x, width, height
    row_tops: tuple


BODY = Tones("#f4a670", "#dd7b3e", "#cb652f", "#994820")
BODY_PIXELS = Tones("#ec9a62", "#cf6a32", "#a94f20")
PLUG = Tones("#d5dde8", "#9aa7b8", "#7f8c9f", "#5c6879")
PLUG_PIXELS = Tones("#a9b8cb", "#72849b", "#5f7087")
TRAY = ("#1a1410", "#3a2a20")
LIGHT = Tones("#ffffff", "#fff3dc", "#ffc27a")
GLOW, GLOW_STRENGTH = "#ff9a3c", 0.30
ROWS = LIGHT

ROUND_JOIN = ' stroke-linejoin="round"'
ARROW_ROUNDING = 3  # the stroke that rounds the arrow's corners
HOLE = "#1c232c"
PLUG_BOX, PLUG_RADIUS = (40, 5, 48, 44), 6
HOLES, HOLE_SIZE, HOLE_RADIUS = (49, 67), (12, 13), 2.5
HOLE_TOP = 15
BODY_BOX, BODY_RADIUS = (18, 37, 92, 86), 19
FRAME = 7.05  # the metal around the tray; with the dark edge's outer half 9 % of the body's width
# The arrow, the rows and their glow are drawn for a frame of 13 and grown about the body's middle to fill the wider tray.
MOTIF_GROWTH, MOTIF_CENTRE = 1.18, (64, 80)
ARROW_CENTRE, ARROW_TOP, ARROW_TIP = 52, 57, 104
SHAFT_HALF, HEAD_HALF, HEAD_HEIGHT = 5.5, 13, 18
ROW_LEFT, ROW_SIZE, ROW_RADIUS, ROW_TOPS = 73, (18, 12), 3.5, (56, 74.5, 93)
# The glow: each stroke's width in units, half of it outside the part, and its share of GLOW_STRENGTH; it ends inside the tray.
GLOW_STEPS = ((11, 0.35), (9, 0.4), (7, 0.45), (5, 0.5))

SMALL = {
    16: Small((5, 0, 6, 4), (6, 9), (1, 1, 2), (1, 4, 14, 12), 1, 1, (4, 6, 2, 5), ((10, 2, 3), (12, 1, 2), (13, 1, 1)), (10, 3, 2), (6, 9, 12)),
    22: Small((6, 0, 10, 6), (8, 12), (2, 2, 2), (2, 6, 18, 16), 2, 2, (7, 9, 2, 5), ((14, 2, 3), (16, 1, 2), (17, 2, 1)), (13, 4, 2), (9, 13, 17)),
    24: Small((7, 0, 10, 7), (9, 13), (2, 2, 3), (2, 7, 20, 17), 2, 2, (7, 10, 2, 6), ((15, 2, 3), (17, 2, 2), (19, 2, 1)), (13, 6, 3), (10, 14, 18)),
    32: Small((9, 0, 14, 9), (11, 18), (3, 3, 3), (3, 9, 26, 23), 2, 3, (9, 14, 4, 6), ((20, 2, 5), (22, 2, 4), (24, 1, 3), (25, 1, 2), (26, 1, 1)), (18, 6, 3), (14, 19, 24)),
}


def box(x, y, width, height, fill, radius=0, more=""):
    """A rectangle; `more` is attributes as text, such as a stroke."""
    corner = f' rx="{radius:g}"' if radius else ""
    return f'<rect x="{x:g}" y="{y:g}" width="{width:g}" height="{height:g}"{corner} fill="{fill}"{more}/>'


def grown(place, by):
    x, y, width, height = place
    return (x - by, y - by, width + 2 * by, height + 2 * by)


def stroke(colour, width, more=""):
    return f' stroke="{colour}" stroke-width="{width:g}"{more}'


def fall(name, *colours):
    """A gradient from the top down through the colours, evenly spaced, used as fill="url(#name)"."""
    stops = "".join(f'<stop offset="{index / (len(colours) - 1):g}" stop-color="{colour}"/>' for index, colour in enumerate(colours))
    return f'<linearGradient id="{name}" x1="0" y1="0" x2="0" y2="1">{stops}</linearGradient>'


def lip():
    """The light upper and the dark lower lip of a metal part."""
    return ('<linearGradient id="lip" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#fff" stop-opacity="0.6"/>'
            '<stop offset="0.35" stop-color="#fff" stop-opacity="0"/><stop offset="0.7" stop-color="#000" stop-opacity="0"/>'
            '<stop offset="1" stop-color="#000" stop-opacity="0.12"/></linearGradient>')


def metal(name, tones, place, radius):
    """A part with its gradient, its dark edge and its lips."""
    return [box(*place, f"url(#{name})", radius, stroke(tones.edge, RIM)), box(*grown(place, -RIM), "none", radius - RIM, stroke("url(#lip)", RIM))]


def big():
    tray_x, tray_y, tray_width, tray_height = tray = grown(BODY_BOX, -FRAME)
    tray_radius = max(6, BODY_RADIUS - FRAME + 4)
    left, right, neck = ARROW_CENTRE - HEAD_HALF, ARROW_CENTRE + HEAD_HALF, ARROW_TIP - HEAD_HEIGHT
    arrow = (f"M{ARROW_CENTRE - SHAFT_HALF} {ARROW_TOP}H{ARROW_CENTRE + SHAFT_HALF}V{neck}H{right}L{ARROW_CENTRE} {ARROW_TIP}L{left} {neck}"
             f"H{ARROW_CENTRE - SHAFT_HALF}Z")
    rows = [(ROW_LEFT, top, *ROW_SIZE) for top in ROW_TOPS]
    parts = [fall("plug", PLUG.top, PLUG.middle, PLUG.bottom), fall("body", BODY.top, BODY.middle, BODY.bottom), lip(), fall("tray", *TRAY),
             fall("light", LIGHT.top, LIGHT.middle, LIGHT.bottom), fall("row", ROWS.top, ROWS.middle, ROWS.bottom)]
    parts += metal("plug", PLUG, PLUG_BOX, PLUG_RADIUS)
    parts += [box(x, HOLE_TOP, *HOLE_SIZE, HOLE, HOLE_RADIUS) for x in HOLES]
    parts += metal("body", BODY, BODY_BOX, BODY_RADIUS)
    # The tray: its upper wall in shadow, its lower one catching the light.
    parts += [box(tray_x - 1, tray_y + 1, tray_width + 2, tray_height + 1, BODY.top, tray_radius + 1),
              box(tray_x - 1, tray_y - 2, tray_width + 2, tray_height + 2, BODY.edge, tray_radius + 1), box(*tray, "url(#tray)", tray_radius)]
    x, y = MOTIF_CENTRE
    parts.append(f'<g transform="translate({x} {y}) scale({MOTIF_GROWTH}) translate({-x} {-y})">')
    for wider, share in GLOW_STEPS:
        opacity = f' stroke-opacity="{GLOW_STRENGTH * share:g}"{ROUND_JOIN}'
        parts.append(f'<path d="{arrow}" fill="none"{stroke(GLOW, wider, opacity)}/>')
        parts += [box(*row, "none", ROW_RADIUS, stroke(GLOW, wider, opacity)) for row in rows]
    parts.append(f'<path d="{arrow}" fill="url(#light)"{stroke("url(#light)", ARROW_ROUNDING, ROUND_JOIN)}/>')
    parts += [box(*row, "url(#row)", ROW_RADIUS) for row in rows]
    parts.append("</g>")
    return parts


def small(size):
    it = SMALL[size]
    x, y, width, height = it.body
    plug_x, plug_y, plug_width, _ = it.plug
    hole_top, hole_width, hole_height = it.hole
    parts = [box(*it.plug, PLUG_PIXELS.middle), box(plug_x, plug_y, plug_width, 1, PLUG_PIXELS.top)]
    parts += [box(column, hole_top, hole_width, hole_height, HOLE) for column in it.hole_columns]
    for step in range(it.corner + 1):
        parts.append(box(x + step, y + it.corner - step, width - 2 * step, height - 2 * (it.corner - step), BODY_PIXELS.middle))
    parts += [box(x + it.corner, y, width - 2 * it.corner, 1, BODY_PIXELS.top),
              box(x + it.corner, y + height - 1, width - 2 * it.corner, 1, BODY_PIXELS.bottom)]
    tray_x, tray_y, tray_width, tray_height = grown(it.body, -it.frame)
    parts += [box(tray_x + 1, tray_y, tray_width - 2, tray_height, TRAY[0]), box(tray_x, tray_y + 1, tray_width, tray_height - 2, TRAY[0])]
    shaft_x, shaft_y, shaft_width, _ = it.shaft
    centre = shaft_x + shaft_width // 2
    parts.append(box(*it.shaft, LIGHT.middle))
    parts.append(box(shaft_x, shaft_y, shaft_width, 1, LIGHT.top))
    parts += [box(centre - half, top, 2 * half, tall, LIGHT.middle if index == 0 else LIGHT.bottom) for index, (top, tall, half) in enumerate(it.head_rows)]
    row_x, row_width, row_height = it.row_places
    for top in it.row_tops:
        parts += [box(row_x, top, row_width, row_height, ROWS.middle), box(row_x, top + row_height - 1, row_width, 1, ROWS.bottom)]
    return parts


def document(size, parts):
    """An SVG file's text; every size but the big one keeps to whole pixels."""
    crisp = "" if size == UNITS else ' shape-rendering="crispEdges"'
    return (f'{HEAD}<svg xmlns="http://www.w3.org/2000/svg" width="{size}" height="{size}" viewBox="0 0 {size} {size}"{crisp}>\n  '
            + "\n  ".join(parts) + "\n</svg>\n")


if __name__ == "__main__":
    folder = Path(__file__).resolve().parent
    (folder / "tidystick.svg").write_text(document(UNITS, big()))
    for side in SMALL:
        (folder / f"tidystick-{side}.svg").write_text(document(side, small(side)))
