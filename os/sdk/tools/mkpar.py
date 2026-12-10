#!/usr/bin/env python3
"""
Nucleo SDK - dall'ELF linkato con os/sdk/par.ld (e -q) al file .par

    mkpar.py app.elf App.par

Il .par (letto da os/main/par.c):
    intestazione  "PAR1", dimensione, NFManifest (le entitlement), posti e misure di codice e dati,
                  punto d'ingresso, numero di rilocazioni e di import, misura dei nomi
    codice        .text (con i letterali), per la IRAM
    dati          .rodata + .data, per la zona del processo (.bss a zero dopo)
    rilocazioni   una parola ciascuna: (posto << 2) | (nei dati << 1) | (punta ai dati)
    import        due parole ciascuno: (posto << 2) | (nei dati << 1), posizione del nome
    nomi          i simboli del sistema da risolvere (NUIViewCreate, malloc, ...), finiti da zero

Solo le rilocazioni assolute a 32 bit (R_XTENSA_32) servono: quelle relative al PC restano giuste
spostando il codice tutto insieme. Una chiamata diretta a una funzione del sistema (senza -mlongcalls)
non si potrebbe risolvere: e' un errore.
"""
import struct
import sys

R_XTENSA_32 = 1
R_XTENSA_SLOT0_OP = 20
SHN_UNDEF = 0
MANIFEST_SIZE = 84


def fail(msg):
    sys.exit("mkpar: " + msg)


class Elf:
    def __init__(self, data):
        self.d = data
        if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
            fail("non e' un ELF a 32 bit little endian")
        (self.e_type, self.e_machine, _, self.e_entry, _, self.e_shoff, _, _, _, _, self.e_shentsize,
         self.e_shnum, self.e_shstrndx) = struct.unpack_from("<HHIIIIIHHHHHH", data, 16)
        self.sections = []
        for i in range(self.e_shnum):
            off = self.e_shoff + i * self.e_shentsize
            name, typ, flags, addr, offset, size, link, info, align, entsize = struct.unpack_from("<IIIIIIIIII", data, off)
            self.sections.append(dict(name_off=name, type=typ, flags=flags, addr=addr, offset=offset, size=size,
                                      link=link, info=info, entsize=entsize, index=i))
        shstr = self.sections[self.e_shstrndx]
        for s in self.sections:
            s["name"] = self.cstr(shstr["offset"] + s["name_off"])
        self.by_name = {s["name"]: s for s in self.sections}
        self.symtab = next((s for s in self.sections if s["type"] == 2), None)
        if not self.symtab:
            fail("niente tabella dei simboli")
        strtab = self.sections[self.symtab["link"]]
        self.syms = []
        for i in range(self.symtab["size"] // 16):
            nm, value, size, info, other, shndx = struct.unpack_from("<IIIBBH", data, self.symtab["offset"] + i * 16)
            self.syms.append(dict(name=self.cstr(strtab["offset"] + nm), value=value, shndx=shndx, type=info & 15))

    def cstr(self, off):
        end = self.d.index(b"\0", off)
        return self.d[off:end].decode()

    def content(self, s):
        return self.d[s["offset"]:s["offset"] + s["size"]] if s["type"] != 8 else bytes(s["size"])


def main():
    if len(sys.argv) != 3:
        fail("uso: mkpar.py app.elf App.par")
    elf = Elf(open(sys.argv[1], "rb").read())
    text = elf.by_name.get(".text")
    rodata = elf.by_name.get(".rodata")
    data = elf.by_name.get(".data")
    bss = elf.by_name.get(".bss")
    if not text or not rodata:
        fail("mancano .text o .rodata: linkare con os/sdk/par.ld")
    for s in elf.sections:
        if s["flags"] & 2 and s["size"] and s["name"] not in (".text", ".rodata", ".data", ".bss"):
            fail("sezione %s non prevista (C++ con costruttori globali? non si puo')" % s["name"])
    text_link, text_bytes = text["addr"], elf.content(text)
    data_link = rodata["addr"]
    blob = bytearray(elf.content(rodata))
    if data and data["size"]:
        gap = data["addr"] - (data_link + len(blob))
        if gap < 0:
            fail(".data prima della fine di .rodata")
        blob += bytes(gap) + elf.content(data)
    bss_size = 0
    if bss and bss["size"]:
        if bss["addr"] < data_link + len(blob):
            fail(".bss sovrapposto ai dati")
        blob += bytes(bss["addr"] - (data_link + len(blob)))     # allineamento: zeri nei dati
        bss_size = bss["size"]
    data_size = len(blob)
    data_end = data_link + data_size + bss_size

    man_sym = next((s for s in elf.syms if s["name"] == "NucleoManifest"), None)
    if not man_sym:
        fail("manca NUCLEO_APP(...) (le entitlement)")
    moff = man_sym["value"] - data_link
    manifest = bytes(blob[moff:moff + MANIFEST_SIZE])
    if manifest[:4] != b"NKM1":
        fail("entitlement rovinate")

    entry = next((s["value"] for s in elf.syms if s["name"] == "NUIMain"), None)
    if entry is None or not text_link <= entry < text_link + len(text_bytes):
        fail("manca NUIMain")

    sec_of = {s["index"]: s for s in elf.sections}
    rels, imps, names = [], [], bytearray()
    name_off = {}
    for rs in elf.sections:
        if rs["type"] != 4:                                     # SHT_RELA
            continue
        target = sec_of[rs["info"]]
        if target["name"] not in (".text", ".rodata", ".data"):
            continue                                            # debug, gia' scartate
        in_data = target["name"] != ".text"
        for i in range(rs["size"] // 12):
            r_offset, r_info, r_addend = struct.unpack_from("<IIi", elf.d, rs["offset"] + i * 12)
            typ, symi = r_info & 0xFF, r_info >> 8
            sym = elf.syms[symi]
            undefined = sym["shndx"] == SHN_UNDEF and symi != 0
            if typ == R_XTENSA_SLOT0_OP and undefined:
                fail("chiamata diretta a %s: compilare con -mlongcalls" % sym["name"])
            if typ != R_XTENSA_32:
                continue
            site = r_offset - (data_link if in_data else text_link)
            if undefined:
                if sym["name"] not in name_off:
                    name_off[sym["name"]] = len(names)
                    names += sym["name"].encode() + b"\0"
                imps.append(((site << 2) | (int(in_data) << 1), name_off[sym["name"]]))
                continue
            # dove punta: la sezione del simbolo, o il valore se e' un simbolo di sezione
            sec = sec_of.get(sym["shndx"])
            value = sym["value"] + r_addend
            if sec and sec["name"] == ".text":
                to_data = False
            elif sec and sec["name"] in (".rodata", ".data", ".bss"):
                to_data = True
            elif text_link <= value <= text_link + len(text_bytes):
                to_data = False
            elif data_link <= value <= data_end:
                to_data = True
            else:
                fail("rilocazione verso un indirizzo assoluto 0x%x (%s)" % (value, sym["name"]))
            rels.append((site << 2) | (int(in_data) << 1) | int(to_data))

    while len(names) % 4:
        names += b"\0"
    pad_text = text_bytes + bytes((-len(text_bytes)) % 4)
    hdr = struct.pack("<4sI", b"PAR1", 128) + manifest + struct.pack(
        "<IIIIIIIII", text_link, len(pad_text), data_link, data_size, bss_size, entry, len(rels), len(imps),
        len(names))
    assert len(hdr) == 128
    out = bytearray(hdr)
    out += pad_text
    out += blob
    out += b"".join(struct.pack("<I", r) for r in rels)
    out += b"".join(struct.pack("<II", a, b) for a, b in imps)
    out += names
    open(sys.argv[2], "wb").write(out)
    name = manifest[4:28].split(b"\0")[0].decode()
    print("%s: codice %d B, dati %d B + %d B a zero, heap %d B, %d rilocazioni, %d import (%d simboli)" % (
        name, len(pad_text), data_size, bss_size, struct.unpack_from("<I", manifest, 76)[0], len(rels), len(imps),
        len(name_off)))


if __name__ == "__main__":
    main()
