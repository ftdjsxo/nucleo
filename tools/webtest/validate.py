#!/usr/bin/env python3
"""
Verifica le uscite delle prove (tools/webtest/run.sh) con ffprobe/ffmpeg.

    python3 tools/webtest/validate.py WORKDIR REPORT.json [...]

Per ogni caso del resoconto: musica = MP3 MPEG-1 Layer III CBR <= 128 kbit/s a 44,1 kHz con
ID3v2.3 (TIT2/TPE1 in UTF-16) e audio identico all'originale se copiato; video = boxdump --check,
ffprobe (mjpeg 320x176 30 fps, mp3 mono 44100), durata come la sorgente (+-0,1 s), decodifica
completa senza errori, e per i video sync* l'allineamento lampo/bip; foto = dimensioni e orientamento.
"""
import json
import os
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BIN = os.path.join(ROOT, 'tools', 'media', 'bin')
FFPROBE = os.path.join(BIN, 'ffprobe')
FFMPEG = os.path.join(BIN, 'ffmpeg')
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boxdump  # noqa: E402


def probe(path):
    out = subprocess.run([FFPROBE, '-v', 'error', '-show_streams', '-show_format', '-of', 'json', path],
                         capture_output=True, text=True)
    return json.loads(out.stdout or '{}'), out.stderr.strip()


def decode_errors(path):
    r = subprocess.run([FFMPEG, '-nostdin', '-v', 'error', '-i', path, '-f', 'null', '-'], capture_output=True, text=True)
    return (r.stderr or '').strip()


def syncsafe(b):
    return (b[0] & 0x7F) << 21 | (b[1] & 0x7F) << 14 | (b[2] & 0x7F) << 7 | (b[3] & 0x7F)


def id3_frames(d):
    if d[:3] != b'ID3':
        return None, {}, 0
    ver = d[3]
    size = syncsafe(d[6:10])
    p, end, fr = 10, 10 + size, {}
    while p + 10 <= end and d[p]:
        fid = d[p:p + 4].decode('latin1')
        fs = struct.unpack('>I', d[p + 4:p + 8])[0]
        fr[fid] = d[p + 10:p + 10 + fs]
        p += 10 + fs
    return ver, fr, end


def source_audio(d):
    """Frame audio dell'originale: senza ID3v2 in testa, APE e ID3v1 in coda"""
    start = 0
    while d[start:start + 3] == b'ID3':
        start += 10 + syncsafe(d[start + 6:start + 10]) + (10 if d[start + 5] & 0x10 else 0)
    end = len(d)
    if d[end - 128:end - 125] == b'TAG':
        end -= 128
    if d[end - 32:end - 24] == b'APETAGEX':
        size, flags = struct.unpack('<I', d[end - 20:end - 16])[0], struct.unpack('<I', d[end - 12:end - 8])[0]
        end -= size + (32 if flags & 0x80000000 else 0)
    while d[start] != 0xFF:
        start += 1
    return d[start:end]


def mp3_frames(d, start):
    """bitrate, frequenza e versione di ogni frame"""
    br = [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320]
    p, out = start, []
    while p + 4 <= len(d):
        if d[p] != 0xFF or (d[p + 1] & 0xFE) != 0xFA:
            return out, f'bad frame header at {p}: {d[p:p + 4].hex()}'
        kb = br[d[p + 2] >> 4]
        sr = [44100, 48000, 32000][(d[p + 2] >> 2) & 3]
        pad = (d[p + 2] >> 1) & 1
        out.append((kb, sr, d[p + 3] >> 6))
        p += 144 * kb * 1000 // sr + pad
    return out, None


def check_music(sd, rec, inputs):
    path = sd + rec['path']
    d = open(path, 'rb').read()
    errs = []
    ver, fr, end = id3_frames(d)
    if ver != 3:
        errs.append(f'ID3 version {ver}')
    if set(fr) - {'TIT2', 'TPE1'}:
        errs.append(f'extra frames {sorted(fr)}')
    for fid, want in (('TIT2', rec['title']), ('TPE1', rec['artist'])):
        if not want:
            if fid in fr:
                errs.append(f'{fid} present but empty expected')
            continue
        b = fr.get(fid, b'')
        if b[:3] != b'\x01\xff\xfe':
            errs.append(f'{fid} not UTF-16 with BOM')
        got = b[3:].decode('utf-16-le').rstrip('\x00')
        if got != want:
            errs.append(f'{fid}={got!r} want {want!r}')
    frames, ferr = mp3_frames(d, end)
    if ferr:
        errs.append(ferr)
    kb = sorted({f[0] for f in frames})
    sr = sorted({f[1] for f in frames})
    modes = sorted({f[2] for f in frames})
    if len(kb) != 1 or kb[0] > 128 or sr[0] not in (32000, 44100, 48000) or len(sr) != 1:
        errs.append(f'frames kbps={kb} sr={sr}')
    if rec.get('passthrough'):
        src = source_audio(open(os.path.join(inputs, rec['input']), 'rb').read())
        if d[end:] != src:
            errs.append('passthrough audio differs from the source frames')
    pj, perr = probe(path)
    st = pj.get('streams', [{}])[0]
    tags = pj.get('format', {}).get('tags', {})
    dec = decode_errors(path)
    if dec:
        errs.append('decode: ' + dec[:200])
    src_dur = float(probe(os.path.join(inputs, rec['input']))[0]['format']['duration'])
    dur = len(frames) * 1152 / sr[0] if frames else 0
    if abs(dur - src_dur) > 0.1:
        errs.append(f'duration {dur:.3f} vs source {src_dur:.3f}')
    summary = (f"{st.get('codec_name')} {st.get('sample_rate')} Hz {st.get('channels')}ch "
               f"{int(st.get('bit_rate', 0)) // 1000} kbit/s CBR={len(kb) == 1} dur={dur:.2f}s (src {src_dur:.2f}) "
               f"title={tags.get('title')!r} artist={tags.get('artist')!r} "
               f"{'PASSTHROUGH(identical frames)' if rec.get('passthrough') else 're-encoded'} modes={modes}")
    return summary, errs


def check_photo(sd, rec, inputs):
    path = sd + rec['path']
    errs = []
    pj, _ = probe(path)
    st = pj['streams'][0]
    w, h = st['width'], st['height']
    if (w > h and (w > 320 or h > 172)) or (w < h and (w > 172 or h > 320)) or (w == h and w > 172):
        errs.append(f'{w}x{h} outside the screen box')
    d = open(path, 'rb').read()
    sof = d.find(b'\xff\xc0')
    if sof < 0 or 0 <= d.find(b'\xff\xc2') < sof:
        errs.append('not baseline')
    exp = rec['expect']
    if (w, h) != (exp['w'], exp['h']):
        errs.append(f'size {w}x{h} want {exp["w"]}x{exp["h"]}')
    dec = decode_errors(path)
    if dec:
        errs.append('decode: ' + dec[:200])
    extra = ''
    if rec['input'] == 'IMG_0006.jpg':
        # grezza: rosso in alto a sinistra, blu in basso a destra; ruotata di 90 orari:
        # rosso in alto a destra, blu in basso a sinistra
        raw = subprocess.run([FFMPEG, '-nostdin', '-v', 'error', '-i', path, '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                             capture_output=True).stdout

        def px(x, y):
            i = (y * w + x) * 3
            return tuple(raw[i:i + 3])
        tr, bl, tl = px(w - 5, 5), px(5, h - 5), px(5, 5)
        extra = f' top-right={tr} bottom-left={bl} top-left={tl}'
        if not (tr[0] > 180 and tr[2] < 80 and bl[2] > 180 and bl[0] < 80 and abs(tl[0] - tl[2]) < 40):
            errs.append('orientation wrong:' + extra)
    return f"{st['codec_name']} {w}x{h} {st.get('pix_fmt')} {len(d)} B{extra}", errs


def sync_marks(path, has_audio):
    """Indice del primo fotogramma bianco dopo 2,5 s e dopo 6,5 s, e inizio dei bip (s)"""
    raw = subprocess.run([FFMPEG, '-nostdin', '-v', 'error', '-i', path, '-vf', 'scale=8:4', '-f', 'rawvideo',
                          '-pix_fmt', 'gray', '-'], capture_output=True).stdout
    lum = [sum(raw[i:i + 32]) / 32 for i in range(0, len(raw), 32)]
    flashes = [i for i, v in enumerate(lum) if v > 235]
    out = {'flash_frames': flashes}
    if has_audio:
        pcm = subprocess.run([FFMPEG, '-nostdin', '-v', 'error', '-i', path, '-vn', '-f', 's16le', '-ac', '1', '-ar', '44100', '-'],
                             capture_output=True).stdout
        n = len(pcm) // 2
        s = struct.unpack(f'<{n}h', pcm[:n * 2])
        onsets = []
        i = 0
        while i < n:
            if abs(s[i]) > 8000:
                onsets.append(round(i / 44100, 4))
                i += 44100      # salta il resto del bip
            i += 1
        out['beep_onsets'] = onsets
        out['audio_seconds'] = round(n / 44100, 3)
    return out


def check_video(sd, rec, inputs):
    path = sd + rec['path']
    errs = []
    d = open(path, 'rb').read()
    import io
    import contextlib
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        info = boxdump.parse(d)
        berrs = boxdump.check(path, d, info)
    errs += ['box: ' + e for e in berrs]
    pj, _ = probe(path)
    vs = [s for s in pj['streams'] if s['codec_type'] == 'video']
    aus = [s for s in pj['streams'] if s['codec_type'] == 'audio']
    v = vs[0] if vs else {}
    if (v.get('codec_name'), v.get('width'), v.get('height'), v.get('r_frame_rate')) != ('mjpeg', 320, 176, '30/1'):
        errs.append(f"video stream {v.get('codec_name')} {v.get('width')}x{v.get('height')} {v.get('r_frame_rate')}")
    a = aus[0] if aus else None
    if rec['expect']['audio'] and (not a or (a['codec_name'], a['channels'], a['sample_rate']) != ('mp3', 1, '44100')):
        errs.append(f'audio stream {a}')
    src, _ = probe(os.path.join(inputs, rec['input']))
    sdur = float(src['format']['duration'])
    svs = [s for s in src['streams'] if s['codec_type'] == 'video']
    if svs and svs[0].get('duration'):
        sdur = float(svs[0]['duration'])
    dur = float(pj['format']['duration'])
    vdur = float(v.get('duration', 0))
    if abs(vdur - sdur) > 0.1:
        errs.append(f'video duration {vdur:.3f} vs source {sdur:.3f}')
    dec = decode_errors(path)
    if dec:
        errs.append('decode: ' + dec[:300])
    sizes = []
    for t in info['tracks']:
        if t.get('handler') == 'vide':
            sizes = t['stsz']
    avg = sum(sizes) / max(1, len(sizes))
    extra = {}
    if rec['input'].startswith('sync'):
        m = sync_marks(path, bool(a))
        extra = m
        want = [90, 210]        # 3,0 s e 7,0 s a 30 fps
        fl = m['flash_frames']
        if [f for f in want if f not in fl] or len(fl) > 4:
            errs.append(f'flash frames {fl} want {want}')
        if a:
            on = m['beep_onsets']
            if len(on) != 2 or abs(on[0] - 3.0) > 0.012 or abs(on[1] - 7.0) > 0.012:
                errs.append(f'beep onsets {on} want [3.0, 7.0] (+-12 ms)')
    st = rec.get('stats', {})
    summary = (f"{v.get('codec_name')} {v.get('width')}x{v.get('height')} {v.get('r_frame_rate')} "
               f"{v.get('nb_frames')} frames avg {avg / 1024:.1f} KB max {max(sizes) / 1024 if sizes else 0:.1f} KB; "
               + (f"audio {a['codec_name']} {a['channels']}ch {a['sample_rate']} Hz {int(a.get('bit_rate', 0)) // 1000} kbit/s; " if a else 'no audio; ')
               + f"duration {dur:.3f}s (video {vdur:.3f}, source {sdur:.3f}); mode={st.get('mode')} rate={st.get('rate')} "
               f"stale={st.get('stale')} jpeg encodes={st.get('encoded')} minQ={st.get('minQ')} time={st.get('ms')} ms"
               + (f'; sync {extra}' if extra else ''))
    return summary, errs


def main():
    work = sys.argv[1]
    sd = os.path.join(work, 'sd')
    inputs = os.path.join(work, 'in')
    bad = 0
    for rep in sys.argv[2:]:
        r = json.load(open(os.path.join(work, 'reports', rep)))
        print(f'### {rep}: {r.get("ua", "")[:90]}')
        if r.get('fatal'):
            print('FATAL', r['fatal'])
            bad += 1
            continue
        for rec in r['cases']:
            head = f"[{rec['kind']}] {rec['input']} -> {rec.get('path')}"
            if rec.get('error'):
                print(f'{head}\n   ERROR {rec["error"]}')
                bad += 1
                continue
            if rec['kind'] == 'orient':
                print(f"{head}  {'FAIL' if rec.get('problem') else 'OK'}  manual EXIF transforms: "
                      + ' '.join(f"{x['o']}:{x['size']}:{'ok' if x['ok'] else 'BAD'}" for x in rec.get('results', [])))
                bad += bool(rec.get('problem'))
                continue
            fn = {'music': check_music, 'photos': check_photo, 'videos': check_video}[rec['kind']]
            try:
                summary, errs = fn(sd, rec, inputs)
            except Exception as e:      # noqa: BLE001
                summary, errs = '', [f'validator exception {e!r}']
            if rec.get('problem'):
                errs.insert(0, 'app: ' + rec['problem'])
            print(f"{head}  {'OK' if not errs else 'FAIL'}  ({rec.get('convertMs')} ms){'  note: ' + rec['note'] if rec.get('note') else ''}")
            print('   ' + summary)
            for e in errs:
                print('   - ' + e)
            bad += bool(errs)
    print(f'\n{bad} problem(s)')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
