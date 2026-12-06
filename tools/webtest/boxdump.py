#!/usr/bin/env python3
"""
Albero dei box di un MP4 (ISO BMFF) con i campi che contano per Nucleo.

    python3 tools/webtest/boxdump.py FILE.mp4            # albero
    python3 tools/webtest/boxdump.py --check FILE.mp4    # verifica il formato atteso dal dispositivo

--check controlla: moov prima di mdat, brand isom, traccia video 'mp4v' 320x176 con esds
OTI 0x6C, 30 fps costanti, campioni JPEG completi (FFD8..FFD9) e <= 256 KB, traccia audio
(se c'e') 'mp4a' OTI 0x6B mono 44100 Hz, 1152 campioni per sample, elst con media_time 1105,
chunk alternati video/audio, titolo in udta/meta/ilst/(c)nam. Esce con 1 se qualcosa non va.
"""
import struct
import sys

CONTAINERS = {b'moov', b'trak', b'mdia', b'minf', b'stbl', b'dinf', b'edts', b'udta', b'ilst', b'\xa9nam', b'\xa9ART'}


def boxes(d, off, end):
    while off + 8 <= end:
        size, typ = struct.unpack('>I4s', d[off:off + 8])
        hdr = 8
        if size == 1:
            size = struct.unpack('>Q', d[off + 8:off + 16])[0]
            hdr = 16
        elif size == 0:
            size = end - off
        if size < hdr or off + size > end:
            raise ValueError(f'box {typ!r} at {off} malformed (size {size})')
        yield typ, off, off + hdr, off + size
        off += size


def desc(d, p):
    tag = d[p]
    p += 1
    n = 0
    for _ in range(4):
        b = d[p]
        p += 1
        n = n << 7 | (b & 0x7F)
        if not b & 0x80:
            break
    return tag, p, n


def esds_info(d, b, e):
    p = b + 4
    tag, p, n = desc(d, p)
    assert tag == 3, 'ES_Descriptor'
    p += 2
    fl = d[p]
    p += 1
    if fl & 0x80:
        p += 2
    if fl & 0x40:
        p += 1 + d[p]
    if fl & 0x20:
        p += 2
    tag, p, n = desc(d, p)
    assert tag == 4, 'DecoderConfigDescriptor'
    oti, st = d[p], d[p + 1]
    buf = int.from_bytes(d[p + 2:p + 5], 'big')
    maxbr, avgbr = struct.unpack('>II', d[p + 5:p + 13])
    dsi = None
    q = p + 13
    if q < p + n and d[q] == 5:
        _, q2, ln = desc(d, q)
        dsi = d[q2:q2 + ln].hex()
    return dict(oti=hex(oti), streamType=hex(st), bufferSize=buf, maxBitrate=maxbr, avgBitrate=avgbr, dsi=dsi)


def parse(d):
    info = {'top': [], 'tracks': [], 'title': None}

    def walk(off, end, depth, ctx):
        for typ, o, b, e in boxes(d, off, end):
            name = typ.decode('latin1')
            extra = ''
            if depth == 0:
                info['top'].append((name, o, e - o))
            if typ == b'ftyp':
                extra = f"major={d[b:b+4].decode()} minor={struct.unpack('>I', d[b+4:b+8])[0]} compat=" + \
                    ','.join(d[x:x + 4].decode() for x in range(b + 8, e, 4))
            elif typ == b'mvhd':
                ts, dur = struct.unpack('>II', d[b + 12:b + 20])
                nxt = struct.unpack('>I', d[b + 96:b + 100])[0]
                extra = f'timescale={ts} duration={dur} ({dur / ts:.3f}s) next_track={nxt}'
                info['mvhd'] = (ts, dur)
            elif typ == b'tkhd':
                fl = int.from_bytes(d[b + 1:b + 4], 'big')
                tid, = struct.unpack('>I', d[b + 12:b + 16])
                dur, = struct.unpack('>I', d[b + 20:b + 24])
                alt, vol = struct.unpack('>hH', d[b + 34:b + 38])
                w, h = struct.unpack('>II', d[b + 76:b + 84])
                extra = f'flags={fl} id={tid} duration={dur} alt_group={alt} volume={vol / 256} size={w / 65536}x{h / 65536}'
                ctx['tkhd'] = dict(flags=fl, id=tid, duration=dur, w=w / 65536, h=h / 65536)
            elif typ == b'elst':
                v = d[b]
                n, = struct.unpack('>I', d[b + 4:b + 8])
                ents = []
                for i in range(n):
                    if v == 1:
                        sd, mt = struct.unpack('>Qq', d[b + 8 + i * 20:b + 24 + i * 20])
                        rate, = struct.unpack('>I', d[b + 24 + i * 20:b + 28 + i * 20])
                    else:
                        sd, mt, rate = struct.unpack('>IiI', d[b + 8 + i * 12:b + 20 + i * 12])
                    ents.append((sd, mt, rate / 65536))
                extra = f'v{v} entries={ents}'
                ctx['elst'] = ents
            elif typ == b'mdhd':
                ts, dur = struct.unpack('>II', d[b + 12:b + 20])
                extra = f'timescale={ts} duration={dur} ({dur / ts:.3f}s)'
                ctx['mdhd'] = (ts, dur)
            elif typ == b'hdlr':
                ht = d[b + 8:b + 12].decode('latin1')
                nm = d[b + 24:e].split(b'\x00')[0].decode('utf-8', 'replace')
                extra = f'type={ht} name={nm!r}'
                if depth >= 2 and 'tkhd' in ctx:
                    ctx['handler'] = ht
            elif typ == b'vmhd' or typ == b'smhd':
                extra = f'flags={int.from_bytes(d[b + 1:b + 4], "big")}'
            elif typ == b'dref':
                n, = struct.unpack('>I', d[b + 4:b + 8])
                kids = [(t.decode('latin1'), int.from_bytes(d[bb + 1:bb + 4], 'big')) for t, _, bb, _ in boxes(d, b + 8, e)]
                extra = f'entries={n} {kids}'
            elif typ == b'stsd':
                n, = struct.unpack('>I', d[b + 4:b + 8])
                for t, eo, eb, ee in boxes(d, b + 8, e):
                    fmt = t.decode('latin1')
                    ent = dict(fmt=fmt, len=ee - eo)
                    if fmt in ('mp4v', 'jpeg', 'mjpa', 'avc1'):
                        ent['w'], ent['h'] = struct.unpack('>HH', d[eo + 32:eo + 36])
                        ent['depth'], = struct.unpack('>H', d[eo + 82:eo + 84])
                        kids = eo + 86
                    else:
                        ent['ver'], = struct.unpack('>H', d[eo + 16:eo + 18])
                        ent['channels'], ent['samplesize'] = struct.unpack('>HH', d[eo + 24:eo + 28])
                        ent['rate'] = struct.unpack('>I', d[eo + 32:eo + 36])[0] / 65536
                        kids = eo + 36
                    for kt, ko, kb, ke in boxes(d, kids, ee):
                        if kt == b'esds':
                            ent['esds'] = esds_info(d, kb, ke)
                        else:
                            ent.setdefault('other', []).append(kt.decode('latin1'))
                    ctx['stsd'] = ent
                extra = f'entries={n} {ctx.get("stsd")}'
            elif typ == b'stts':
                n, = struct.unpack('>I', d[b + 4:b + 8])
                ents = [struct.unpack('>II', d[b + 8 + i * 8:b + 16 + i * 8]) for i in range(n)]
                ctx['stts'] = ents
                extra = f'entries={n} {ents[:4]}{"..." if n > 4 else ""}'
            elif typ == b'stsc':
                n, = struct.unpack('>I', d[b + 4:b + 8])
                ents = [struct.unpack('>III', d[b + 8 + i * 12:b + 20 + i * 12]) for i in range(n)]
                ctx['stsc'] = ents
                extra = f'entries={n} {ents[:4]}{"..." if n > 4 else ""}'
            elif typ == b'stsz':
                fixed, n = struct.unpack('>II', d[b + 4:b + 12])
                sizes = [fixed] * n if fixed else list(struct.unpack(f'>{n}I', d[b + 12:b + 12 + 4 * n]))
                ctx['stsz'] = sizes
                extra = f'count={n} fixed={fixed} min={min(sizes) if sizes else 0} max={max(sizes) if sizes else 0} ' \
                        f'avg={sum(sizes) / max(1, n):.0f}'
            elif typ in (b'stco', b'co64'):
                n, = struct.unpack('>I', d[b + 4:b + 8])
                fmtc = 'Q' if typ == b'co64' else 'I'
                w = 8 if typ == b'co64' else 4
                offs = list(struct.unpack(f'>{n}{fmtc}', d[b + 8:b + 8 + w * n]))
                ctx['stco'] = offs
                extra = f'chunks={n} first={offs[:3]}'
            elif typ == b'stss':
                n, = struct.unpack('>I', d[b + 4:b + 8])
                extra = f'entries={n}'
            elif typ == b'data':
                tp, = struct.unpack('>I', d[b:b + 4])
                val = d[b + 8:e]
                extra = f'type={tp} value={val.decode("utf-8", "replace")!r}'
                if ctx.get('item') == b'\xa9nam':
                    info['title'] = val.decode('utf-8', 'replace')
            elif typ == b'mdat':
                extra = f'payload={e - b}'
            print(f'{"  " * depth}{name} [{o}+{e - o}] {extra}')
            if typ == b'trak':
                t = {}
                walk(b, e, depth + 1, t)
                info['tracks'].append(t)
            elif typ == b'meta':
                walk(b + 4, e, depth + 1, ctx)
            elif typ in CONTAINERS:
                if depth >= 1 and ctx is not None and typ in (b'\xa9nam', b'\xa9ART'):
                    ctx['item'] = typ
                walk(b, e, depth + 1, ctx)

    walk(0, len(d), 0, {})
    return info


def sample_table(t):
    sizes = t['stsz']
    offs = t['stco']
    stsc = t['stsc']
    out = []      # (offset, size, chunk)
    s = 0
    for i, (first, spc, _) in enumerate(stsc):
        nxt = stsc[i + 1][0] if i + 1 < len(stsc) else len(offs) + 1
        for c in range(first, nxt):
            o = offs[c - 1]
            for _ in range(spc):
                if s >= len(sizes):
                    break
                out.append((o, sizes[s], c))
                o += sizes[s]
                s += 1
    return out


def check(path, d, info):
    errs = []
    top = [n for n, _, _ in info['top']]
    if 'moov' not in top or 'mdat' not in top or top.index('moov') > top.index('mdat'):
        errs.append(f'moov must precede mdat: {top}')
    if top[0] != 'ftyp' or d[8:12] != b'isom':
        errs.append('ftyp/isom missing')
    vids = [t for t in info['tracks'] if t.get('handler') == 'vide']
    auds = [t for t in info['tracks'] if t.get('handler') == 'soun']
    if len(vids) != 1:
        errs.append(f'{len(vids)} video tracks')
        return errs
    v = vids[0]
    sd = v['stsd']
    if sd['fmt'] != 'mp4v' or (sd['w'], sd['h']) != (320, 176) or sd.get('esds', {}).get('oti') != '0x6c' or \
            sd['esds'].get('streamType') != '0x11':
        errs.append(f'video sample entry: {sd}')
    ts, dur = v['mdhd']
    if not (len(v['stts']) == 1 and v['stts'][0][1] * 30 == ts):
        errs.append(f'video not constant 30 fps: timescale {ts} stts {v["stts"][:3]}')
    if v['tkhd']['flags'] & 1 == 0 or (v['tkhd']['w'], v['tkhd']['h']) != (320, 176):
        errs.append(f'tkhd: {v["tkhd"]}')
    vs = sample_table(v)
    if len(vs) != len(v['stsz']):
        errs.append('video sample table incomplete')
    for i, (o, s, _) in enumerate(vs):
        if s > 256 * 1024:
            errs.append(f'video sample {i} is {s} bytes')
        if d[o:o + 2] != b'\xff\xd8' or d[o + s - 2:o + s] != b'\xff\xd9':
            errs.append(f'video sample {i} at {o} is not a complete JPEG')
            break
        sof = d.find(b'\xff\xc0', o, o + s)
        if sof < 0 or d.find(b'\xff\xc2', o, o + s) >= 0 and d.find(b'\xff\xc2', o, o + s) < d.find(b'\xff\xda', o, o + s):
            errs.append(f'video sample {i} not baseline')
            break
        h, w = struct.unpack('>HH', d[sof + 5:sof + 9])
        if (w, h) != (320, 176):
            errs.append(f'video sample {i} is {w}x{h}')
            break
    chunks = [(v['stco'][c - 1], 'v') for c in range(1, len(v['stco']) + 1)]
    if auds:
        a = auds[0]
        sd = a['stsd']
        if sd['fmt'] != 'mp4a' or sd['channels'] != 1 or sd['rate'] != 44100 or sd.get('esds', {}).get('oti') != '0x6b' or \
                sd['esds'].get('streamType') != '0x15' or sd['esds'].get('dsi'):
            errs.append(f'audio sample entry: {sd}')
        ts, dur = a['mdhd']
        if ts != 44100 or len(a['stts']) != 1 or a['stts'][0][1] != 1152:
            errs.append(f'audio timing: {ts} {a["stts"]}')
        el = a.get('elst')
        mts, mdur = info['mvhd']
        if not el or len(el) != 1 or el[0][1] != 1105 or el[0][0] != mdur:
            errs.append(f'audio elst {el} (movie duration {mdur})')
        for i, (o, s, _) in enumerate(sample_table(a)):
            if d[o] != 0xFF or (d[o + 1] & 0xFE) != 0xFA:
                errs.append(f'audio sample {i} is not an MPEG-1 Layer III frame')
                break
        chunks += [(a['stco'][c - 1], 'a') for c in range(1, len(a['stco']) + 1)]
    chunks.sort()
    pattern = ''.join(k for _, k in chunks)
    if auds and 'va' not in pattern:
        errs.append('chunks not interleaved')
    if not info['title']:
        errs.append('no title in udta/meta/ilst/(c)nam')
    print(f'chunks: {len(chunks)} order: {pattern[:40]}{"..." if len(pattern) > 40 else ""}')
    return errs


def main():
    args = sys.argv[1:]
    do_check = '--check' in args
    args = [a for a in args if a != '--check']
    bad = False
    for path in args:
        d = open(path, 'rb').read()
        print(f'== {path} ({len(d)} bytes)')
        info = parse(d)
        if do_check:
            errs = check(path, d, info)
            print('CHECK:', 'OK' if not errs else 'FAIL')
            for e in errs:
                print('  -', e)
            bad |= bool(errs)
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
