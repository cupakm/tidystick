#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Draws app/icons/png/tidystick-SIZE.png from the SVGs in app/icons: a size with a drawing of its own
(tidystick-SIZE.svg) from that, every other from tidystick.svg. Run after changing a drawing; CMakeLists.txt lists the
same sizes.

Needs librsvg through PyGObject and pycairo (Debian: python3-gi, python3-gi-cairo, gir1.2-rsvg-2.0).
"""
from pathlib import Path

import cairo
import gi

gi.require_version("Rsvg", "2.0")
from gi.repository import Rsvg

SIZES = (16, 22, 24, 32, 48, 64, 128, 256, 512)
ICONS = Path(__file__).resolve().parent.parent / "app" / "icons"


def draw(size: int) -> None:
    own = ICONS / f"tidystick-{size}.svg"
    drawing = Rsvg.Handle.new_from_file(str(own if own.exists() else ICONS / "tidystick.svg"))
    surface = cairo.ImageSurface(cairo.FORMAT_ARGB32, size, size)
    viewport = Rsvg.Rectangle()
    viewport.x = viewport.y = 0
    viewport.width = viewport.height = size
    drawing.render_document(cairo.Context(surface), viewport)
    surface.write_to_png(str(ICONS / "png" / f"tidystick-{size}.png"))


def main() -> None:
    (ICONS / "png").mkdir(exist_ok=True)
    for size in SIZES:
        draw(size)


if __name__ == "__main__":
    main()
