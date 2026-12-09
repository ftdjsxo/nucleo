#!/usr/bin/env python3
"""
Font del terminale: Source Code Pro Semibold (SIL Open Font License 1.1) in celle 6x11, 4 bpp.

  mkmono.py SourceCodePro-Semibold.ttf OUT.c

Un byte per cella sullo schermo del terminale (term.h):
  0x20..0x7E  ASCII
  0x80..0x9F  linee e blocchi disegnati qui (i bordi di htop, tmux, mc), piu' qualche simbolo
  0xA0..0xFF  Latin-1 (lettere accentate)
Ogni glifo: 11 righe da 6 pixel, due pixel per byte (nibble alto a sinistra), 33 byte.
"""
import sys
from PIL import Image, ImageDraw, ImageFont

CW, CH, BASE = 6, 11, 9         # cella e linea di base (righe 0..8 sopra, 9..10 discendenti)
MID_X, MID_Y = 2, 5             # dove passano le linee dei riquadri

# linee: bit 0 sinistra, 1 destra, 2 su, 3 giu' (dal centro della cella al bordo)
L, R, U, D = 1, 2, 4, 8
BOX = {
    0x80: L | R,          # ─
    0x81: U | D,          # │
    0x82: R | D,          # ┌
    0x83: L | D,          # ┐
    0x84: R | U,          # └
    0x85: L | U,          # ┘
    0x86: U | D | R,      # ├
    0x87: U | D | L,      # ┤
    0x88: L | R | D,      # ┬
    0x89: L | R | U,      # ┴
    0x8A: L | R | U | D,  # ┼
}
# blocchi: funzione (x, y) -> intensita' 0..15
BLOCKS = {
    0x8B: lambda x, y: 15,                                  # █
    0x8C: lambda x, y: 15 if (x + y) % 2 == 0 else 0,       # ▒
    0x8D: lambda x, y: 15 if x % 2 == 0 and y % 2 == 0 else 0,  # ░
    0x8E: lambda x, y: 15 if y < 5 else 0,                  # ▀ (meta' alta: 5 righe di 11)
    0x8F: lambda x, y: 15 if y >= 5 else 0,                 # ▄
    0x90: lambda x, y: 15 if x < 3 else 0,                  # ▌
    0x91: lambda x, y: 15 if x >= 3 else 0,                 # ▐
}
# simboli presi dal font
SYMBOLS = {
    0x92: "•",  # •
    0x93: "…",  # …
    0x94: "◆",  # ◆
    0x95: "≤",  # ≤
    0x96: "≥",  # ≥
    0x97: "π",  # π
    0x98: "≠",  # ≠
    0x99: "←",  # ←
    0x9A: "→",  # →
    0x9B: "↑",  # ↑
    0x9C: "↓",  # ↓
    0x9D: "€",  # €
}
# spunte disegnate a mano (Source Code Pro non le ha)
PIXELS = {
    0x9E: ["......", "......", "......", ".....#", "....##", "#..##.", "####..", ".##...", "......", "......", "......"],
    0x9F: ["......", "......", "......", "##..##", ".####.", "..##..", ".####.", "##..##", "......", "......", "......"],
}


def glyph_text(font, ch):
    img = Image.new("L", (CW, CH), 0)
    adv = font.getlength(ch)
    ImageDraw.Draw(img).text(((CW - adv) / 2, BASE), ch, font=font, fill=255, anchor="ls")
    return [[min(15, (img.getpixel((x, y)) * 15 + 127) // 255) for x in range(CW)] for y in range(CH)]


def glyph_box(bits):
    g = [[0] * CW for _ in range(CH)]
    if bits & L:
        for x in range(0, MID_X + 1):
            g[MID_Y][x] = 15
    if bits & R:
        for x in range(MID_X, CW):
            g[MID_Y][x] = 15
    if bits & U:
        for y in range(0, MID_Y + 1):
            g[y][MID_X] = 15
    if bits & D:
        for y in range(MID_Y, CH):
            g[y][MID_X] = 15
    return g


def pack(g):
    out = []
    for y in range(CH):
        for x in range(0, CW, 2):
            out.append(g[y][x] << 4 | g[y][x + 1])
    return out


def main():
    src, dst = sys.argv[1], sys.argv[2]
    font = ImageFont.truetype(src, 10)
    glyphs = {}
    for c in range(0x20, 0x7F):
        glyphs[c] = glyph_text(font, chr(c))
    for c, bits in BOX.items():
        glyphs[c] = glyph_box(bits)
    for c, fn in BLOCKS.items():
        glyphs[c] = [[fn(x, y) for x in range(CW)] for y in range(CH)]
    for c, ch in SYMBOLS.items():
        glyphs[c] = glyph_text(font, ch)
    for c, rows in PIXELS.items():
        glyphs[c] = [[15 if ch == "#" else 0 for ch in r] for r in rows]
    for c in range(0xA0, 0x100):
        glyphs[c] = glyph_text(font, chr(c))
    lines = ["/* Generato da tools/mkmono.py da Source Code Pro Semibold (SIL Open Font License 1.1) */",
             '#include "term.h"', "",
             "/* 0x20..0xFF, 33 byte per glifo; 0x7F e' vuoto */",
             "const uint8_t term_font[224][33] = {"]
    for c in range(0x20, 0x100):
        g = glyphs.get(c, [[0] * CW for _ in range(CH)])
        lines.append("    { " + ", ".join("0x%02x" % b for b in pack(g)) + " },")
    lines.append("};")
    lines.append("")
    open(dst, "w").write("\n".join(lines))


if __name__ == "__main__":
    main()
