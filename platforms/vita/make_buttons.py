"""Draws the button symbols of the Vita into src/buttons.bin: make_buttons.py [picture to look at them]

They take the place of the GameCube buttons, see src/buttons.cpp. Everything is drawn here, nothing comes from the game.
"""
import math
import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

FINE = 8  # Drawn this much larger, then made smaller
DARK, EDGE, RIM = (30, 32, 38), (12, 13, 16), (186, 190, 200)
BLUE, RED, PINK, GREEN, WHITE = (128, 172, 236), (238, 88, 84), (232, 146, 200), (74, 200, 150), (236, 238, 242)


class Drawing:
    """Coordinates go from -1 to 1. Color and shape stay apart, so that no dark line comes in between."""

    def __init__(self, size):
        self.size, self.n = size, size * FINE
        self.color = Image.new("RGB", (self.n, self.n))
        self.alpha = Image.new("L", (self.n, self.n))

    def at(self, *points):
        return [((x + 1) * self.n / 2, (y + 1) * self.n / 2) for x, y in points]

    def paint(self, color, shape):
        mask = Image.new("L", (self.n, self.n))
        shape(ImageDraw.Draw(mask))
        self.color.paste(color, (0, 0), mask)
        self.alpha.paste(255, (0, 0), mask)

    def circle(self, color, r, x=0.0, y=0.0):
        self.paint(color, lambda d: d.ellipse([*self.at((x - r, y - r))[0], *self.at((x + r, y + r))[0]], 255))

    def ring(self, color, r, width):
        w = round(width * self.n / 2)
        self.paint(color, lambda d: d.ellipse([*self.at((-r, -r))[0], *self.at((r, r))[0]], outline=255, width=w))

    def lines(self, color, points, width, closed=False):
        points = self.at(*points)
        w = width * self.n / 2

        def shape(d):
            for a, b in zip(points, points[1:] + points[:1] if closed else points[1:]):
                d.line([a, b], 255, round(w))
            for x, y in points:
                d.ellipse([x - w / 2, y - w / 2, x + w / 2, y + w / 2], 255)
        self.paint(color, shape)

    def pill(self, color, w, h):
        a, b = self.at((-w, -h), (w, h))
        self.paint(color, lambda d: d.rounded_rectangle([*a, *b], h * self.n / 2, 255))

    def text(self, color, text, width, height, bold=0.1, y=0.0, x=0.0):
        """As large as fits into width and height"""
        font = ImageFont.load_default(200)
        stroke = round(200 * bold)
        box = font.getbbox(text, stroke_width=stroke)
        im = Image.new("L", (box[2] - box[0], box[3] - box[1]))
        ImageDraw.Draw(im).text((-box[0], -box[1]), text, 255, font, stroke_width=stroke)
        w, h = round(width * self.n), round(height * self.n)
        if im.width * h < im.height * w * 0.8:  # Letters may get up to a quarter wider, no more
            w = round(im.width * h / im.height / 0.8)
        im = im.resize((w, h), Image.LANCZOS)
        place = (round((self.n - w) / 2 + x * self.n / 2), round((self.n - h) / 2 + y * self.n / 2))
        self.color.paste(color, place, im)
        self.alpha.paste(255, place, im)

    def disc(self):
        self.circle(EDGE, 0.99)
        self.circle(RIM, 0.95)
        self.circle(DARK, 0.84)

    def cross(self, s=0.62, w=0.24):
        self.lines(BLUE, [(-s, -s), (s, s)], w)
        self.lines(BLUE, [(-s, s), (s, -s)], w)

    def round(self, s=0.72, w=0.24):
        self.ring(RED, s + w / 2, w)

    def square(self, s=0.62, w=0.24):
        self.lines(PINK, [(-s, -s), (s, -s), (s, s), (-s, s)], w, True)

    def triangle(self, s=0.82, w=0.24, y=0.16):
        self.lines(GREEN, [(s * math.cos(a), y + s * math.sin(a)) for a in (math.radians(k) for k in (-90, 30, 150))], w, True)

    def stick(self):
        self.disc()
        self.ring((112, 116, 126), 0.7, 0.09)

    def label(self, text, width):
        self.pill(EDGE, 0.99, 0.43)
        self.pill(RIM, 0.95, 0.39)
        self.pill(DARK, 0.88, 0.32)
        self.text(WHITE, text, width, 0.2, 0.05)

    def rear(self):
        """The rear touchpad, of which the middle counts"""
        self.panel(EDGE, -0.99, -0.55, 0.99, 0.55, 0.24)
        self.panel(RIM, -0.95, -0.51, 0.95, 0.51, 0.21)
        self.panel(DARK, -0.87, -0.43, 0.87, 0.43, 0.14)
        self.panel((44, 104, 196), -0.42, -0.43, 0.42, 0.43, 0.06)
        self.text(WHITE, "TOUCH", 0.78, 0.23, 0.05)

    def shoulders(self):
        for x, letter in (-0.5, "L"), (0.5, "R"):
            self.panel(EDGE, x - 0.48, -0.42, x + 0.48, 0.42, 0.2)
            self.panel(RIM, x - 0.44, -0.38, x + 0.44, 0.38, 0.17)
            self.panel(DARK, x - 0.36, -0.3, x + 0.36, 0.3, 0.1)
            self.text(WHITE, letter, 0.17, 0.21, 0.06, x=x)

    def panel(self, color, x0, y0, x1, y1, r):
        a, b = self.at((x0, y0), (x1, y1))
        self.paint(color, lambda d: d.rounded_rectangle([*a, *b], r * self.n / 2, 255))

    def burst(self):
        points = [(r * math.cos(k * math.pi / 12), r * math.sin(k * math.pi / 12)) for k in range(24) for r in [0.99 if k % 2 else 0.76]]
        self.paint(WHITE, lambda d: d.polygon(self.at(*points), 255))
        self.circle(DARK, 0.7)

    def finished(self):
        # Colors next to the shape go on outside of it, for the filter of the GPU
        spread = self.color.copy()
        small = self.color.resize((self.size, self.size), Image.BOX)
        alpha = self.alpha.resize((self.size, self.size), Image.BOX)
        color, a = small.load(), alpha.load()
        n = self.size
        out = {(x, y): tuple(min(255, c * 255 // a[x, y]) for c in color[x, y]) for y in range(n) for x in range(n) if a[x, y]}
        for _ in range(3):
            more = {}
            for y in range(n):
                for x in range(n):
                    if (x, y) not in out:
                        near = [out[p] for p in ((x + i, y + j) for i in (-1, 0, 1) for j in (-1, 0, 1)) if p in out]
                        if near:
                            more[x, y] = tuple(sum(c) // len(near) for c in zip(*near))
            out.update(more)
        im = Image.new("RGBA", (n, n))
        for y in range(n):
            for x in range(n):
                im.putpixel((x, y), (*out.get((x, y), (0, 0, 0)), a[x, y]))
        return im


def draw(size, *steps):
    d = Drawing(size)
    for step in steps:
        step(d)
    return d.finished()


# The order is that of the names in src/buttons.cpp
D = Drawing
PICTURES = [
    draw(64, D.disc),
    draw(32, D.cross),
    draw(32, D.round),
    draw(32, D.square),
    draw(32, D.triangle),
    draw(64, D.rear),
    draw(8),
    draw(48, lambda d: d.text(WHITE, "START", 0.9, 0.3, 0.06)),
    draw(64, D.stick, lambda d: d.text(WHITE, "R", 0.26, 0.34, 0.08)),
    draw(48, D.disc, lambda d: d.cross(0.36, 0.17)),
    draw(48, D.disc, lambda d: d.round(0.42, 0.17)),
    draw(48, D.disc, lambda d: d.square(0.36, 0.17)),
    draw(48, D.disc, lambda d: d.triangle(0.5, 0.17, 0.1)),
    draw(48, D.rear),
    draw(48, D.stick, lambda d: d.text(WHITE, "R", 0.26, 0.34, 0.08)),
    draw(48, D.burst, lambda d: d.cross(0.3, 0.16)),
    draw(64, D.shoulders),
]


def bti(im):
    """A texture as the game knows it: ResTIMG, then RGBA8 in blocks of 4x4"""
    n = im.width
    head = struct.pack(">BBHHBBBBHiBBBBBBbbBBhi", 6, 1, n, n, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 1, 0, 0, 32)
    data, p = bytearray(head), im.load()
    for by in range(0, n, 4):
        for bx in range(0, n, 4):
            block = [p[bx + x, by + y] for y in range(4) for x in range(4)]
            data += b"".join(bytes((c[3], c[0])) for c in block) + b"".join(bytes((c[1], c[2])) for c in block)
    return bytes(data)


if __name__ == "__main__":
    files, offset, table = [bti(p) for p in PICTURES], 0, []
    for f in files:
        assert len(f) % 32 == 0
        table.append(offset)
        offset += len(f)
    head = struct.pack("<32I", *table, *[0] * (32 - len(table)))
    (Path(__file__).parent / "src/buttons.bin").write_bytes(head + b"".join(files))
    if len(sys.argv) > 1:
        sheet = Image.new("RGB", (8 * 140, 420), (96, 110, 84))
        for i, p in enumerate(PICTURES):
            big = p.resize((128, 128), Image.BICUBIC)
            sheet.paste(big, (i % 8 * 140 + 4, i // 8 * 140 + 4), big)
            small = p.resize((30, 30), Image.BILINEAR)
            sheet.paste(small, (i % 8 * 140 + 108, i // 8 * 140 + 108), small)
        sheet.save(sys.argv[1])
