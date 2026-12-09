#!/usr/bin/env python3
"""
Rasterizza Space Grotesk (OFL) in atlanti 4 bpp per il renderer di Nucleo.

  mkfont.py FONT.ttf OUT.c

Ogni dimensione diventa un font_t: glifi ASCII 32..126 piu' il grado (slot 127),
metrica in pixel, avanzamento in 1/16 di pixel (posizionamento sub-pixel del testo).
"""
import sys
from PIL import Image, ImageDraw, ImageFont

# nome, dimensione in px, peso (asse wght 300..700)
SIZES = [
    ("font_label", 10, 600),   # etichette maiuscole spaziate
    ("font_body", 13, 450),    # testo
    ("font_title", 17, 550),   # titoli di riga
    ("font_head", 24, 600),    # titoli di schermata
]

CHARS = [chr(c) for c in range(32, 127)] + ["°"]


def render(path, size, weight):
    font = ImageFont.truetype(path, size)
    try:
        font.set_variation_by_axes([weight])
    except Exception:
        pass
    ascent, descent = font.getmetrics()
    glyphs, bits = [], bytearray()
    for ch in CHARS:
        adv = font.getlength(ch)
        x0, y0, x1, y1 = font.getbbox(ch, anchor="ls")
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        off = len(bits)
        if w and h:
            img = Image.new("L", (w, h), 0)
            ImageDraw.Draw(img).text((-x0, -y0), ch, font=font, fill=255, anchor="ls")
            px = list(img.getdata())
            nib = [min(15, (v * 15 + 127) // 255) for v in px]
            if len(nib) & 1:
                nib.append(0)
            for i in range(0, len(nib), 2):
                bits.append((nib[i] << 4) | nib[i + 1])
        glyphs.append((off, w, h, x0, y0, round(adv * 16)))
    return glyphs, bits, ascent, descent


def main():
    src, out = sys.argv[1], sys.argv[2]
    lines = ['/* Generato da tools/mkfont.py da Space Grotesk (SIL Open Font License 1.1) */',
             '#include "font.h"', ""]
    for name, size, weight in SIZES:
        glyphs, bits, asc, desc = render(src, size, weight)
        lines.append("static const uint8_t %s_bits[%d] = {" % (name, len(bits)))
        for i in range(0, len(bits), 24):
            lines.append("    " + ", ".join("0x%02x" % b for b in bits[i:i + 24]) + ",")
        lines.append("};")
        lines.append("static const font_glyph_t %s_glyphs[%d] = {" % (name, len(glyphs)))
        for g in glyphs:
            lines.append("    { %d, %d, %d, %d, %d, %d }," % g)
        lines.append("};")
        lines.append("const font_t %s = { %s_glyphs, %s_bits, %d, %d, %d };" %
                     (name, name, name, asc, desc, asc + desc))
        lines.append("")
    open(out, "w").write("\n".join(lines))


if __name__ == "__main__":
    main()
