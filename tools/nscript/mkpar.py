#!/usr/bin/env python3
"""Un'app NucleoScript (.js) in un .par, come quelle che scrive Claude dal dispositivo.

    tools/nscript/mkpar.py app.js "Nome" [ICONA] [-o OUT.par]

ICONA: 7 byte esadecimali (una riga ciascuno dall'alto, bit 6 = il punto a sinistra), es. "08 08 08 7F 08 08 08".
Sulla scheda: /apps/Claude/<Nome>.par (File > apps > Claude, o aggiungila alla home)."""
import argparse
import struct
import sys

SCRIPT_HEAP = 15 * 1024 + 256     # NK_SCRIPT_HEAP (os/main/nk.h)
NFProcessScript = 1 << 5

ap = argparse.ArgumentParser()
ap.add_argument("js")
ap.add_argument("name")
ap.add_argument("icon", nargs="?", default="7F 41 5D 55 5D 41 7F")
ap.add_argument("-o", "--out")
a = ap.parse_args()

src = open(a.js, "rb").read()
icon = bytes(int(x, 16) & 0x7F for x in a.icon.split())
if len(icon) != 7:
    sys.exit("l'icona vuole 7 byte")
name = a.name.encode()[:23]
man = b"NKM1" + name.ljust(24, b"\0") + icon + bytes([NFProcessScript]) + b"".ljust(40, b"\0") + \
    struct.pack("<II", SCRIPT_HEAP, 1)
assert len(man) == 84
hdr = b"PAR1" + struct.pack("<I", 128) + man + struct.pack("<9I", 0, len(src), 0, 0, 0, 0, 0, 0, 0)
assert len(hdr) == 128
out = a.out or a.name + ".par"
open(out, "wb").write(hdr + src)
print(f"{out}: {len(src)} byte di script")
