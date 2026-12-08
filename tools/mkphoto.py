#!/usr/bin/env python3
"""Converte una foto nell'immagine dell'app Acqua di Nucleo (172x320 o 240x320, RGB565).

    python3 tools/mkphoto.py FOTO.jpg [--width 172|240] [--crop X Y W H] [--credit "TESTO"]

Senza --crop prende il ritaglio centrale piu' grande con le proporzioni dello
schermo (larghezza:320). Il ridimensionamento lo fa sips di macOS; qui si legge il
BMP risultante e si riduce a 16 bit con la diffusione dell'errore di
Floyd-Steinberg, che evita le bande nei cieli e nell'acqua. Scrive
os/main/photo.c (o photo_240.c) con i pixel gia' nell'ordine dei byte del pannello, compilata
solo dalla build con quella larghezza di schermo (LCD_W in lcd.h).
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

W, H = 172, 320
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def sips_size(path):
    out = subprocess.run(["sips", "-g", "pixelWidth", "-g", "pixelHeight", path],
                         check=True, capture_output=True, text=True).stdout
    vals = {}
    for line in out.splitlines():
        if ":" in line and "pixel" in line:
            k, v = line.split(":")
            vals[k.strip()] = int(v)
    return vals["pixelWidth"], vals["pixelHeight"]


def read_bmp(path):
    data = open(path, "rb").read()
    if data[:2] != b"BM":
        sys.exit("BMP non valido")
    off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if bpp not in (24, 32):
        sys.exit(f"BMP a {bpp} bit non gestito")
    step = bpp // 8
    stride = (w * step + 3) & ~3
    rows = []
    for y in range(abs(h)):
        src = y if h < 0 else abs(h) - 1 - y
        base = off + src * stride
        row = []
        for x in range(w):
            b, g, r = data[base + x * step: base + x * step + 3]
            row.append([float(r), float(g), float(b)])
        rows.append(row)
    return w, abs(h), rows


def dither565(rows):
    """Floyd-Steinberg verso 5-6-5 bit; restituisce i valori RGB565"""
    out = []
    levels = (31, 63, 31)
    for y in range(H):
        line = []
        for x in range(W):
            px = rows[y][x]
            q = []
            for c in range(3):
                v = min(255.0, max(0.0, px[c]))
                n = int(v * levels[c] / 255.0 + 0.5)
                back = n * 255.0 / levels[c]
                err = v - back
                q.append(n)
                if x + 1 < W:
                    rows[y][x + 1][c] += err * 7 / 16
                if y + 1 < H:
                    if x > 0:
                        rows[y + 1][x - 1][c] += err * 3 / 16
                    rows[y + 1][x][c] += err * 5 / 16
                    if x + 1 < W:
                        rows[y + 1][x + 1][c] += err * 1 / 16
            line.append((q[0] << 11) | (q[1] << 5) | q[2])
        out.append(line)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("photo")
    ap.add_argument("--crop", nargs=4, type=int, metavar=("X", "Y", "W", "H"))
    ap.add_argument("--credit", default="", help="didascalia mostrata nell'app")
    ap.add_argument("--width", type=int, default=172, choices=(172, 240), help="larghezza dello schermo")
    ap.add_argument("--out")
    a = ap.parse_args()
    global W
    W = a.width
    if not a.out:
        a.out = os.path.join(ROOT, "os", "main", "photo.c" if W == 172 else f"photo_{W}.c")

    sw, sh = sips_size(a.photo)
    if a.crop:
        cx, cy, cw, ch = a.crop
    else:
        if sw * H > sh * W:
            ch = sh
            cw = sh * W // H
        else:
            cw = sw
            ch = sw * H // W
        cx, cy = (sw - cw) // 2, (sh - ch) // 2
    if cx < 0 or cy < 0 or cx + cw > sw or cy + ch > sh:
        sys.exit(f"ritaglio fuori dalla foto ({sw}x{sh})")

    with tempfile.TemporaryDirectory() as tmp:
        crop = os.path.join(tmp, "crop.png")
        bmp = os.path.join(tmp, "out.bmp")
        subprocess.run(["sips", "-s", "format", "png", "--cropToHeightWidth", str(ch), str(cw),
                        "--cropOffset", str(cy), str(cx), a.photo, "--out", crop],
                       check=True, capture_output=True)
        subprocess.run(["sips", "-s", "format", "bmp", "-z", str(H), str(W), crop, "--out", bmp],
                       check=True, capture_output=True)
        w, h, rows = read_bmp(bmp)
    if (w, h) != (W, H):
        sys.exit(f"sips ha prodotto {w}x{h}")

    px = dither565(rows)
    credit = a.credit.replace("\\", "").replace('"', "'")
    with open(a.out, "w") as f:
        f.write("/* Generato da tools/mkphoto.py: non modificare a mano */\n")
        f.write(f"/* Sorgente: {os.path.basename(a.photo)}, ritaglio {cx},{cy} {cw}x{ch} */\n")
        f.write('#include <stdint.h>\n#include "lcd.h"\n')
        f.write(f'#if LCD_W == {W}\n\n')
        f.write(f'const char *const photo_credit = "{credit}";\n\n')
        f.write(f"/* {W}x{H} RGB565, byte nell'ordine del pannello (big-endian) */\n")
        f.write(f"const uint16_t photo_px[{W * H}] = {{\n")
        for y in range(H):
            vals = []
            for x in range(W):
                v = px[y][x]
                vals.append("0x%04x" % (((v & 0xFF) << 8) | (v >> 8)))
            f.write("    " + ",".join(vals) + ",\n")
        f.write("};\n#endif\n")
    print(f"{a.out}: {W}x{H} da {sw}x{sh}, ritaglio {cx},{cy} {cw}x{ch}")


if __name__ == "__main__":
    main()
