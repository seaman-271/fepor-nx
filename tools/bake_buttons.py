#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Draw the Switch buttons shown in the game's menus into switch-720/render/button_font.h.

Run by hand when they change; the build only uses the header. The header holds one .png file with
cells of 128x128: the buttons of kSwitchButtons (controls.h), then the ones of button_pictures.cpp.
Needs Pillow and Noto Sans Bold (SIL Open Font License 1.1).
"""
import io
import os
import sys
from PIL import Image, ImageDraw, ImageFont

CELL, BIG = 128, 4  # drawn four times as large
LIGHT, DARK, EDGE = (238, 238, 242), (44, 44, 52), (24, 24, 30)


def font(size):
    path = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/fonts/noto/NotoSans-Bold.ttf"
    return ImageFont.truetype(path, size * BIG)


class Cell:
    def __init__(self):
        self.image = Image.new("RGBA", (CELL * BIG, CELL * BIG), EDGE + (0,))
        self.d = ImageDraw.Draw(self.image)

    def disc(self, r, colour, x=64, y=64):
        self.d.ellipse([(x - r) * BIG, (y - r) * BIG, (x + r) * BIG, (y + r) * BIG], fill=colour + (255,))

    def box(self, x0, y0, x1, y1, r, colour, corners=None):
        self.d.rounded_rectangle([x0 * BIG, y0 * BIG, x1 * BIG, y1 * BIG], r * BIG, fill=colour + (255,), corners=corners)

    def shape(self, points, colour):
        self.d.polygon([(x * BIG, y * BIG) for x, y in points], fill=colour + (255,))

    def text(self, text, size, colour=DARK, y=64):
        f = font(size)
        x0, y0, x1, y1 = self.d.textbbox((0, 0), text, font=f)
        self.d.text((64 * BIG - (x0 + x1) / 2, y * BIG - (y0 + y1) / 2), text, font=f, fill=colour + (255,))

    def done(self):
        return self.image.resize((CELL, CELL), Image.Resampling.LANCZOS)


def face(letter):
    c = Cell()
    c.disc(62, EDGE)
    c.disc(55, LIGHT)
    c.text(letter, 80)
    return c.done()


def shoulder(name):
    """L and R: flat keys with one round corner. ZL and ZR are higher."""
    c = Cell()
    top, left = 14 if len(name) > 1 else 26, name[-1] == "L"
    for inset, colour in ((0, EDGE), (7, LIGHT)):
        big, small = 44 - inset, 14 - inset // 2
        x0, y0, x1, y1 = [v * BIG for v in (2 + inset, top + inset, 126 - inset, 128 - top - inset)]
        big *= BIG
        mask = Image.new("L", c.image.size)
        d = ImageDraw.Draw(mask)
        d.rounded_rectangle([x0, y0, x1, y1], small * BIG, fill=255)
        # the round corner
        d.rectangle([x0, y0, x0 + big, y0 + big] if left else [x1 - big, y0, x1, y0 + big], fill=0)
        ex = x0 if left else x1 - 2 * big
        d.pieslice([ex, y0, ex + 2 * big, y0 + 2 * big], 180 if left else 270, 270 if left else 360, fill=255)
        c.image.paste(colour + (255,), (0, 0), mask)
    c.text(name, 66)
    return c.done()


def plus():
    c = Cell()
    c.disc(62, EDGE)
    c.disc(55, LIGHT)
    c.box(56, 30, 72, 98, 3, DARK)
    c.box(30, 56, 98, 72, 3, DARK)
    return c.done()


def arrow(c, side, colour, tip=2, foot=17, half=17):
    points = {"up": [(64, tip), (64 - half, foot), (64 + half, foot)]}["up"]
    turn = {"up": lambda x, y: (x, y), "down": lambda x, y: (x, 128 - y),
            "left": lambda x, y: (y, x), "right": lambda x, y: (128 - y, x)}[side]
    c.shape([turn(x, y) for x, y in points], colour)


def stick(letter, sides=(), press=False):
    c = Cell()
    r = 44 if sides else 62
    for side in sides:
        arrow(c, side, EDGE, 0, 26, 27)
    c.disc(r, EDGE)
    c.disc(r - 6, LIGHT)
    c.disc(r - 12, DARK)
    c.disc(r - 16, LIGHT)
    for side in sides:
        arrow(c, side, (250, 206, 60), 6, 20, 15)
    c.text(letter, 38 if sides else 54, y=56 if press else 64)
    if press:
        c.shape([(50, 84), (78, 84), (64, 98)], DARK)
    return c.done()


def dpad():
    c = Cell()
    for inset, colour in ((0, EDGE), (7, LIGHT)):
        c.box(42 + inset, 2 + inset, 86 - inset, 126 - inset, 8, colour)
        c.box(2 + inset, 42 + inset, 126 - inset, 86 - inset, 8, colour)
    for side in ("up", "down", "left", "right"):
        arrow(c, side, DARK, 18, 32, 10)
    return c.done()


def main():
    every = ("up", "down", "left", "right")
    cells = [face("A"), face("B"), face("X"), face("Y"), shoulder("L"), shoulder("R"), shoulder("ZL"), shoulder("ZR"), plus(),
             stick("L", press=True), stick("R", press=True), stick("L"), stick("R"), dpad(), stick("L", ("up", "down")),
             stick("L", ("left", "right")), stick("L", every)]
    sheet = Image.new("RGBA", (CELL, CELL * len(cells)))
    for i, cell in enumerate(cells):
        sheet.paste(cell, (0, i * CELL))
    # All of it is grey but the arrows: 64 colours are enough.
    small = sheet.quantize(64, method=Image.Quantize.FASTOCTREE)
    out = io.BytesIO()
    small.save(out, "PNG", optimize=True)
    data = out.getvalue()
    here = os.path.dirname(os.path.abspath(__file__))
    with open(os.path.join(here, "..", "switch-720" if os.path.isdir(os.path.join(here, "..", "switch-720")) else "switch",
                           "render", "button_font.h"), "w") as f:
        f.write("// Made by tools/bake_buttons.py: %d pictures of 128x128 in one .png file. Letters: Noto Sans Bold (OFL 1.1).\n"
                "#pragma once\n\n#include <cstdint>\n\nnamespace fepor_nx {\n\nconstexpr int kButtonCells = %d;\n"
                "inline constexpr uint8_t kButtonPng[] = {\n" % (len(cells), len(cells)))
        for i in range(0, len(data), 24):
            f.write("    " + ",".join(str(b) for b in data[i:i + 24]) + ",\n")
        f.write("};\n\n}  // namespace fepor_nx\n")
    if len(sys.argv) > 2:
        small.convert("RGBA").save(sys.argv[2])
    print(len(data), "bytes")


main()
