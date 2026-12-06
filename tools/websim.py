#!/usr/bin/env python3
"""
Nucleo Sync - finto dispositivo per sviluppare e provare l'app web senza la scheda.

    python3 tools/websim.py [--root DIR] [--port 8090]

Serve os/web/ su / e l'API HTTP del dispositivo (/api/...) sopra una cartella locale che fa
da microSD (predefinita run/websd). Solo libreria standard di Python 3.

GET /api/info?now=<unix s> regola l'orologio (il dispositivo non ha RTC); GET /api/library
risponde "ready": false mentre il dispositivo riscandisce la scheda.

Spotify: GET/POST/DELETE /api/spotify e /api/spotify/speaker tengono lo stato in memoria
(--spotify-state remote,free,offline,speaker,playing,failed,disabled per partire da un caso preciso).
/login serve l'app come fa il dispositivo. Per le prove c'e' un finto Spotify su /__fake_spotify
(api/token con verifica PKCE, v1/me): l'app lo usa se localStorage.nucleoSpotifyTest lo indica.

Opzioni utili per provare i casi d'errore:
  --total MB        capacita' simulata della scheda (507 quando non c'e' piu' spazio)
  --sd STATE        ready | absent | pending
  --accent HEX      #FF5A1F (arancio), #E8192C (rosso), #F4F4F4 (bianco)
  --lag S           ritardo della libreria dopo una scrittura (il dispositivo riscandisce)
  --latency MS      ritardo di ogni richiesta API
  --rate KBS        limita la velocita' degli upload (KB/s): il dispositivo fa circa 800
Per i test automatici (tools/webtest): /webtest/ serve tools/webtest, /__samples/ la cartella
di --samples, POST /__report?name=X scrive il corpo in --reports/X.
"""
import argparse
import base64
import hashlib
import json
import mimetypes
import os
import shutil
import socket
import struct
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.dirname(HERE)
WEB = os.path.join(PROJECT, 'os', 'web')
WEBTEST = os.path.join(HERE, 'webtest')

mimetypes.add_type('text/javascript', '.js')
mimetypes.add_type('font/ttf', '.ttf')
mimetypes.add_type('audio/mpeg', '.mp3')
mimetypes.add_type('video/mp4', '.mp4')


class ApiError(Exception):
    def __init__(self, status, msg):
        super().__init__(msg)
        self.status = status
        self.msg = msg


# ------------------------------------------------------------------ lettura dei media (come il firmware)

def syncsafe(b):
    return (b[0] & 0x7F) << 21 | (b[1] & 0x7F) << 14 | (b[2] & 0x7F) << 7 | (b[3] & 0x7F)


def id3_text(d):
    if not d:
        return ''
    enc, d = d[0], d[1:]
    try:
        if enc == 0:
            s = d.decode('latin1')
        elif enc == 1:
            s = d.decode('utf-16')
        elif enc == 2:
            s = d.decode('utf-16-be')
        else:
            s = d.decode('utf-8')
    except UnicodeDecodeError:
        s = d.decode('latin1', 'replace')
    return s.split('\x00')[0].strip()


MP3_BR = {1: [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320],
          2: [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160]}
MP3_SR = {3: [44100, 48000, 32000], 2: [22050, 24000, 16000], 0: [11025, 12000, 8000]}


def mp3_header(b, i):
    if i + 4 > len(b) or b[i] != 0xFF or (b[i + 1] & 0xE6) != 0xE2:   # solo Layer III
        return None
    ver = (b[i + 1] >> 3) & 3
    bri, sri, pad = b[i + 2] >> 4, (b[i + 2] >> 2) & 3, (b[i + 2] >> 1) & 1
    if ver == 1 or bri in (0, 15) or sri == 3:
        return None
    kbps = MP3_BR[1 if ver == 3 else 2][bri]
    sr = MP3_SR[ver][sri]
    spf = 1152 if ver == 3 else 576
    return dict(kbps=kbps, sr=sr, spf=spf, len=spf // 8 * kbps * 1000 // sr + pad)


def mp3_info(path):
    title = artist = ''
    with open(path, 'rb') as f:
        d = f.read()
    start, end = 0, len(d)
    if end >= 128 and d[-128:-125] == b'TAG':
        end -= 128
        title = d[-125:-95].split(b'\x00')[0].decode('latin1').strip()
        artist = d[-95:-65].split(b'\x00')[0].decode('latin1').strip()
    if d[end - 32:end - 24] == b'APETAGEX':
        size, flags = struct.unpack('<I', d[end - 20:end - 16])[0], struct.unpack('<I', d[end - 12:end - 8])[0]
        end -= size + (32 if flags & 0x80000000 else 0)
    while d[start:start + 3] == b'ID3' and len(d) >= start + 10:
        ver, flags = d[start + 3], d[start + 5]
        tag_end = start + 10 + syncsafe(d[start + 6:start + 10]) + (10 if flags & 0x10 else 0)
        p = start + 10
        if flags & 0x40 and ver >= 3:
            p += syncsafe(d[p:p + 4]) if ver == 4 else 4 + struct.unpack('>I', d[p:p + 4])[0]
        fh = 6 if ver == 2 else 10
        while p + fh <= tag_end and d[p]:
            fid = d[p:p + (3 if ver == 2 else 4)]
            if ver == 2:
                fs = int.from_bytes(d[p + 3:p + 6], 'big')
            elif ver == 4:
                fs = syncsafe(d[p + 4:p + 8])
            else:
                fs = struct.unpack('>I', d[p + 4:p + 8])[0]
            body = d[p + fh:p + fh + fs]
            if fid in (b'TIT2', b'TT2'):
                title = id3_text(body) or title
            elif fid in (b'TPE1', b'TP1'):
                artist = id3_text(body) or artist
            p += fh + fs
        start = tag_end
    # primo frame (con conferma del successivo), poi conteggio
    i = start
    h = None
    while i < min(end, start + 65536):
        h = mp3_header(d, i)
        if h and (i + h['len'] >= end or mp3_header(d, i + h['len'])):
            break
        h = None
        i += 1
    if not h:
        return None
    frames = 0
    kbps_sum = 0
    j = i
    while j < end:
        hh = mp3_header(d, j)
        if not hh:
            break
        frames += 1
        kbps_sum += hh['kbps']
        j += hh['len']
    dur = frames * h['spf'] / h['sr']
    return dict(title=title, artist=artist, duration=round(dur, 2), kbps=round(kbps_sum / max(1, frames)))


def mp4_info(path):
    title = ''
    dur = 0.0
    with open(path, 'rb') as f:
        size = os.fstat(f.fileno()).st_size
        pos = 0
        moov = None
        while pos + 8 <= size:
            f.seek(pos)
            h = f.read(16)
            sz, typ = struct.unpack('>I4s', h[:8])
            hdr = 8
            if sz == 1:
                sz = struct.unpack('>Q', h[8:16])[0]
                hdr = 16
            elif sz == 0:
                sz = size - pos
            if sz < hdr:
                break
            if typ == b'moov':
                f.seek(pos + hdr)
                moov = f.read(min(sz - hdr, 16 << 20))
                break
            pos += sz
    if moov is None:
        return None

    def find(d, typ):
        p = 0
        while p + 8 <= len(d):
            sz, t = struct.unpack('>I4s', d[p:p + 8])
            if sz < 8:
                return None
            if t == typ:
                return d[p + 8:p + sz]
            p += sz
        return None
    mv = find(moov, b'mvhd')
    if mv:
        if mv[0] == 1:
            ts, du = struct.unpack('>IQ', mv[20:32])
        else:
            ts, du = struct.unpack('>II', mv[12:20])
        dur = du / ts if ts else 0
    u = find(moov, b'udta')
    m = find(u, b'meta') if u else None
    il = find(m[4:], b'ilst') if m else None
    nm = find(il, b'\xa9nam') if il else None
    da = find(nm, b'data') if nm else None
    if da and len(da) > 8:
        title = da[8:].decode('utf-8', 'replace')
    return dict(title=title, duration=round(dur, 2))


# ------------------------------------------------------------------ stato del finto dispositivo

class Device:
    def __init__(self, args):
        self.args = args
        self.root = os.path.abspath(args.root)
        self.wifi = {'ssid': '', 'password': ''}
        self.upload_lock = threading.Lock()
        self.lib_lock = threading.Lock()
        self.lib = None
        self.lib_version = 0
        self.lib_key = None
        self.dirty_at = 0.0
        self.cache = {}
        self.clock = 0
        self.spotify_init(args.spotify_state)
        for d in ('music', 'video', 'photos'):
            os.makedirs(os.path.join(self.root, d), exist_ok=True)

    # percorsi: assoluti sulla scheda, senza '..'
    def real(self, p, must_exist=True):
        if p is None or not p.startswith('/') or '\x00' in p or '\\' in p:
            raise ApiError(400, 'bad path')
        parts = [x for x in p.split('/') if x]
        if any(x in ('.', '..') for x in parts):
            raise ApiError(400, 'bad path')
        r = os.path.join(self.root, *parts) if parts else self.root
        if must_exist and not os.path.exists(r):
            raise ApiError(404, 'not found')
        return r

    # Spotify: telecomando ufficiale (refresh token dell'app dell'utente) e altoparlante sperimentale
    def spotify_init(self, spec):
        f = set(x.strip() for x in (spec or '').split(',') if x.strip())
        self.sp_flags = f
        self.sp = {'client_id': '', 'refresh_token': '', 'user': '', 'product': '', 'online': False, 'error': ''}
        self.spk = {'enabled': 'disabled' not in f, 'token': '', 'user': '', 'state': 'off', 'error': '', 't': 0.0}
        if 'remote' in f:
            self.sp.update(client_id='0123456789abcdef0123456789abcdef', refresh_token='demo', user='Demo User',
                           product='free' if 'free' in f else 'premium', online='offline' not in f,
                           error='No internet connection' if 'offline' in f else '')
        if 'speaker' in f:
            self.spk.update(token='demo', user='Demo User', state='failed' if 'failed' in f else 'playing' if 'playing' in f else 'ready',
                            error='Spotify refused the audio key (account not eligible)' if 'failed' in f else '')

    def spotify_state(self):
        k = self.spk
        if k['token'] and k['state'] == 'connecting' and time.time() - k['t'] > 2:
            if 'failed' in self.sp_flags:
                k.update(state='failed', error='Spotify refused the audio key (account not eligible)')
            else:
                k.update(state='ready', error='')
        sp = self.sp
        return {'client_id': sp['client_id'], 'logged_in': bool(sp['refresh_token']), 'user': sp['user'],
                'product': sp['product'], 'online': sp['online'], 'error': sp['error'],
                'speaker': {'enabled': k['enabled'], 'logged_in': bool(k['token']), 'user': k['user'],
                            'state': k['state'] if k['enabled'] else 'off', 'error': k['error']}}

    def used(self):
        n = 0
        for dp, dn, fn in os.walk(self.root):
            for f in fn:
                try:
                    n += os.path.getsize(os.path.join(dp, f))
                except OSError:
                    pass
        return n

    def space(self):
        total = self.args.total * 1024 * 1024
        free = max(0, total - self.used())
        try:
            free = min(free, shutil.disk_usage(self.root).free)
        except OSError:
            pass
        return total, free

    def scan(self):
        music, video, photos = [], [], []

        def walk(sub, exts):
            base = os.path.join(self.root, sub)
            for dp, dn, fn in os.walk(base):
                dn[:] = sorted(x for x in dn if not x.startswith('.'))
                for f in sorted(fn):
                    if f.startswith('.') or os.path.splitext(f)[1].lower() not in exts:
                        continue
                    full = os.path.join(dp, f)
                    yield '/' + os.path.relpath(full, self.root).replace(os.sep, '/'), full
        for p, full in walk('music', ('.mp3',)):
            st = os.stat(full)
            key = (full, st.st_size, st.st_mtime)
            info = self.cache.get(key)
            if info is None:
                try:
                    info = mp3_info(full)
                except Exception:
                    info = None
                self.cache[key] = info
            if not info:
                continue
            title = info['title'] or os.path.splitext(os.path.basename(p))[0]
            music.append(dict(path=p, title=title, artist=info['artist'], duration=info['duration'],
                              kbps=info['kbps'], size=st.st_size))
        for p, full in walk('video', ('.mp4',)):
            st = os.stat(full)
            key = (full, st.st_size, st.st_mtime)
            info = self.cache.get(key)
            if info is None:
                try:
                    info = mp4_info(full)
                except Exception:
                    info = None
                self.cache[key] = info
            if not info:
                continue
            video.append(dict(path=p, title=info['title'] or os.path.splitext(os.path.basename(p))[0],
                              duration=info['duration'], size=st.st_size))
        for p, full in walk('photos', ('.jpg', '.jpeg')):
            photos.append(dict(path=p, size=os.path.getsize(full)))
        return music, video, photos

    def library(self):
        with self.lib_lock:
            # dopo una scrittura il dispositivo riscandisce: per --lag secondi resta la vecchia
            # libreria con "ready": false
            ready = self.lib is not None and time.time() - self.dirty_at >= self.args.lag
            if self.lib is None or ready:
                music, video, photos = self.scan()
                key = json.dumps([music, video, photos], sort_keys=True)
                if key != self.lib_key:
                    self.lib_key = key
                    self.lib_version += 1
                self.lib = dict(music=music, video=video, photos=photos)
                ready = time.time() - self.dirty_at >= self.args.lag
            return dict(version=self.lib_version, ready=ready, **self.lib)

    def touched(self):
        with self.lib_lock:
            self.dirty_at = time.time()


def host_ip():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(('10.255.255.255', 1))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except OSError:
        return '127.0.0.1'


# ------------------------------------------------------------------ HTTP

class Handler(BaseHTTPRequestHandler):
    server_version = 'NucleoSim/0.1'
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *a):
        if not self.server.dev.args.quiet:
            sys.stderr.write('%s %s\n' % (self.command, fmt % a if a else fmt))

    @property
    def dev(self):
        return self.server.dev

    def send_json(self, obj, status=200, headers=None):
        body = json.dumps(obj, ensure_ascii=False).encode('utf-8')
        self.send_response(status)
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.send_header('Content-Type', 'application/json; charset=utf-8')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def send_file(self, path, extra=None, cache=False):
        ctype = mimetypes.guess_type(path)[0] or 'application/octet-stream'
        if ctype.startswith('text/') or ctype in ('application/json', 'text/javascript'):
            ctype += '; charset=utf-8'
        size = os.path.getsize(path)
        self.send_response(200)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(size))
        self.send_header('Cache-Control', 'max-age=3600' if cache else 'no-cache')
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command == 'HEAD':
            return
        with open(path, 'rb') as f:
            shutil.copyfileobj(f, self.wfile, 64 * 1024)

    def drain(self):
        if self.command not in ('PUT', 'POST') or getattr(self, 'consumed', False):
            return
        left = int(self.headers.get('Content-Length') or 0)
        while 0 < left <= (4 << 30):
            chunk = self.rfile.read(min(left, 256 * 1024))
            if not chunk:
                break
            left -= len(chunk)
        self.consumed = True

    def body(self):
        self.consumed = True
        n = self.headers.get('Content-Length')
        if n is None:
            raise ApiError(411, 'Content-Length required')
        return self.rfile.read(int(n))

    def static(self, base, rel):
        rel = urllib.parse.unquote(rel)
        parts = [x for x in rel.split('/') if x]
        if any(x in ('.', '..') for x in parts):
            return self.send_json({'error': 'bad path'}, 400)
        p = os.path.join(base, *parts)
        if os.path.isdir(p):
            p = os.path.join(p, 'index.html')
        if not os.path.isfile(p):
            return self.send_json({'error': 'not found'}, 404)
        return self.send_file(p)

    def route(self):
        self.consumed = False
        u = urllib.parse.urlsplit(self.path)
        q = {k: v[0] for k, v in urllib.parse.parse_qs(u.query, keep_blank_values=True).items()}
        path = u.path
        if path.startswith('/api/'):
            if self.dev.args.latency:
                time.sleep(self.dev.args.latency / 1000)
            try:
                return self.api(path[5:], q)
            except ApiError as e:
                # il corpo di un PUT rifiutato si legge e si scarta: chiudendo con dati non letti il
                # browser vedrebbe un reset della connessione invece della risposta JSON
                self.drain()
                self.close_connection = True
                return self.send_json({'error': e.msg}, e.status)
            except (BrokenPipeError, ConnectionResetError):
                raise
            except Exception as e:      # noqa: BLE001
                self.close_connection = True
                return self.send_json({'error': f'internal: {e}'}, 500)
        if path.startswith('/__fake_spotify/'):
            return self.fake_spotify(path[len('/__fake_spotify'):])
        if path in ('/login', '/login/') and self.command in ('GET', 'HEAD'):
            return self.static(WEB, '/')        # il dispositivo serve l'app anche su /login (ritorno da Spotify)
        if path.startswith('/webtest/') and self.command in ('GET', 'HEAD'):
            return self.static(WEBTEST, path[len('/webtest/'):])
        if path.startswith('/__samples/') and self.dev.args.samples and self.command in ('GET', 'HEAD'):
            return self.static(self.dev.args.samples, path[len('/__samples/'):])
        if path == '/__report' and self.command == 'POST' and self.dev.args.reports:
            name = os.path.basename(q.get('name', 'report.json')) or 'report.json'
            os.makedirs(self.dev.args.reports, exist_ok=True)
            with open(os.path.join(self.dev.args.reports, name), 'wb') as f:
                f.write(self.body())
            return self.send_json({'ok': True})
        if self.command in ('GET', 'HEAD'):
            return self.static(WEB, path)
        return self.send_json({'error': 'method not allowed'}, 405)

    def api(self, ep, q):
        dev = self.dev
        m = self.command
        sd = dev.args.sd
        if ep == 'info' and m == 'GET':
            # ?now=<unix s>: il dispositivo non ha orologio e lo regola da qui; il finto lo ricorda soltanto
            if q.get('now', '').isdigit():
                dev.clock = int(q['now'])
            total, free = dev.space() if sd == 'ready' else (0, 0)
            return self.send_json({
                'name': dev.args.name, 'fw': '0.1-sim', 'accent': dev.args.accent,
                'net': {'mode': 'sta' if dev.wifi['ssid'] and dev.args.sta else 'ap',
                        'ssid': dev.wifi['ssid'] if dev.wifi['ssid'] and dev.args.sta else 'NUCLEO-51M0',
                        'ip': dev.args.ip or host_ip()},
                'sd': {'state': sd, 'total': total, 'free': free},
                'screen': {'w': 172, 'h': 320}})
        if ep == 'wifi':
            if m == 'GET':
                return self.send_json({'ssid': dev.wifi['ssid'], 'mode': 'ap'})
            if m == 'POST':
                try:
                    j = json.loads(self.body() or b'{}')
                except ValueError:
                    raise ApiError(400, 'bad json')
                ssid = str(j.get('ssid', ''))
                pw = str(j.get('password', ''))
                if len(ssid.encode()) > 32 or len(pw.encode()) > 64 or (pw and len(pw) < 8):
                    raise ApiError(400, 'SSID up to 32 bytes, password 8-64 characters')
                dev.wifi = {'ssid': ssid, 'password': pw}
                return self.send_json({'ok': True})
        if ep.startswith('spotify'):
            return self.spotify(ep, m)
        if sd != 'ready':
            raise ApiError(503, 'no card' if sd == 'absent' else 'card not ready')
        if ep == 'library' and m == 'GET':
            return self.send_json(dev.library())
        if ep == 'list' and m == 'GET':
            p = q.get('path', '/')
            r = dev.real(p)
            if not os.path.isdir(r):
                raise ApiError(400, 'not a folder')
            ents = []
            for e in os.scandir(r):
                st = e.stat()
                ents.append({'name': e.name, 'dir': e.is_dir(), 'size': 0 if e.is_dir() else st.st_size,
                             'mtime': int(st.st_mtime)})
            return self.send_json({'path': p, 'entries': ents})
        if ep == 'file':
            p = q.get('path')
            if m in ('GET', 'HEAD'):
                r = dev.real(p)
                if os.path.isdir(r):
                    raise ApiError(400, 'is a folder')
                extra = {}
                if q.get('dl') == '1':
                    name = os.path.basename(r)
                    ascii_name = name.encode('ascii', 'replace').decode().replace('"', '_').replace('?', '_')
                    extra['Content-Disposition'] = \
                        f'attachment; filename="{ascii_name}"; filename*=UTF-8\'\'{urllib.parse.quote(name)}'
                return self.send_file(r, extra)
            if m == 'PUT':
                return self.put(p, q)
            if m == 'DELETE':
                r = dev.real(p)
                if r == dev.root:
                    raise ApiError(400, 'cannot delete the root')
                if os.path.isdir(r):
                    if os.listdir(r) and q.get('recursive') != '1':
                        raise ApiError(409, 'folder not empty')
                    shutil.rmtree(r)
                else:
                    os.remove(r)
                dev.touched()
                return self.send_json({'ok': True})
        if ep == 'rename' and m == 'POST':
            a = dev.real(q.get('from'))
            b = dev.real(q.get('to'), must_exist=False)
            if a == dev.root or b == dev.root:
                raise ApiError(400, 'bad path')
            same = os.path.normcase(a) == os.path.normcase(b) or a.lower() == b.lower()
            if os.path.exists(b) and not same:
                raise ApiError(409, 'already exists')
            if not os.path.isdir(os.path.dirname(b)):
                raise ApiError(404, 'destination folder not found')
            if (b + os.sep).startswith(a + os.sep):
                raise ApiError(400, 'cannot move a folder into itself')
            os.rename(a, b)
            dev.touched()
            return self.send_json({'ok': True})
        if ep == 'mkdir' and m == 'POST':
            r = dev.real(q.get('path'), must_exist=False)
            if os.path.exists(r):
                raise ApiError(409, 'already exists')
            os.makedirs(r)
            dev.touched()
            return self.send_json({'ok': True})
        raise ApiError(404, 'unknown endpoint')

    def spotify(self, ep, m):
        dev = self.dev
        if ep == 'spotify' and m == 'GET':
            return self.send_json(dev.spotify_state())
        if ep in ('spotify', 'spotify/speaker') and m == 'POST':
            try:
                j = json.loads(self.body() or b'{}')
            except ValueError:
                raise ApiError(400, 'bad json')
            if ep == 'spotify':
                cid = str(j.get('client_id', ''))
                if len(cid) != 32 or any(c not in '0123456789abcdef' for c in cid.lower()) or not j.get('refresh_token'):
                    raise ApiError(400, 'client_id (32 hex digits) and refresh_token are required')
                dev.sp.update(client_id=cid, refresh_token=str(j['refresh_token']), user=str(j.get('user', '')),
                              product=str(j.get('product', '')), online='offline' not in dev.sp_flags,
                              error='No internet connection' if 'offline' in dev.sp_flags else '')
            else:
                if not j.get('access_token'):
                    raise ApiError(400, 'access_token is required')
                dev.spk.update(token=str(j['access_token']), user=str(j.get('user', '')), state='connecting', error='',
                               t=time.time())
            return self.send_json({'ok': True})
        if ep == 'spotify' and m == 'DELETE':
            dev.sp.update(refresh_token='', user='', product='', online=False, error='')
            return self.send_json({'ok': True})
        if ep == 'spotify/speaker' and m == 'DELETE':
            dev.spk.update(token='', user='', state='off', error='')
            return self.send_json({'ok': True})
        raise ApiError(404, 'unknown endpoint')

    # Finto Spotify per le prove: il codice "ok:<code_challenge>[:free|:forbidden|:ratelimited]" vale solo con il
    # verifier giusto; ratelimited fa rispondere 429 al profilo (come capita con i client molto usati)
    def fake_spotify(self, sub):
        dev = self.dev
        if sub == '/api/token' and self.command == 'POST':
            f = {k: v[0] for k, v in urllib.parse.parse_qs(self.body().decode(), keep_blank_values=True).items()}
            dev.fake_log = getattr(dev, 'fake_log', []) + [f]
            parts = f.get('code', '').split(':')
            cid = f.get('client_id', '')
            want = base64.urlsafe_b64encode(hashlib.sha256(f.get('code_verifier', '').encode()).digest()).rstrip(b'=').decode()
            redir = 'http://127.0.0.1:8080/login' if cid == '65b708073fc0480ea92a077233ca87bd' else 'http://127.0.0.1:8080/'
            if f.get('grant_type') != 'authorization_code' or len(parts) < 2 or parts[0] != 'ok':
                return self.send_json({'error': 'invalid_grant', 'error_description': 'Invalid authorization code'}, 400)
            if parts[1] != want:
                return self.send_json({'error': 'invalid_grant', 'error_description': 'code_verifier was incorrect'}, 400)
            if f.get('redirect_uri') != redir:
                return self.send_json({'error': 'invalid_grant', 'error_description': 'Invalid redirect URI'}, 400)
            flavor = parts[2] if len(parts) > 2 else 'premium'
            return self.send_json({'access_token': f'AT.{flavor}.{cid}', 'token_type': 'Bearer', 'expires_in': 3600,
                                   'refresh_token': f'RT.{cid}', 'scope': 'fake'})
        if sub == '/v1/me' and self.command == 'GET':
            auth = self.headers.get('Authorization', '')
            if not auth.startswith('Bearer AT.'):
                return self.send_json({'error': {'status': 401, 'message': 'No token provided'}}, 401)
            flavor = auth.split('.')[1]
            if flavor == 'forbidden':
                return self.send_json({'error': {'status': 403, 'message': 'User not registered in the Developer Dashboard'}}, 403)
            if flavor == 'ratelimited':
                return self.send_json({'error': {'status': 429, 'message': 'API rate limit exceeded'}}, 429, {'Retry-After': '1'})
            return self.send_json({'display_name': 'Test User', 'id': 'testuser', 'product': 'free' if flavor == 'free' else 'premium'})
        if sub == '/log' and self.command == 'GET':
            return self.send_json(getattr(dev, 'fake_log', []))
        return self.send_json({'error': 'not found'}, 404)

    def put(self, p, q):
        dev = self.dev
        r = dev.real(p, must_exist=False)
        if r == dev.root or p.endswith('/'):
            raise ApiError(400, 'bad path')
        n = self.headers.get('Content-Length')
        if n is None:
            raise ApiError(411, 'Content-Length required')
        n = int(n)
        if os.path.isdir(r):
            raise ApiError(409, 'a folder with this name exists')
        if os.path.exists(r) and q.get('overwrite') != '1':
            raise ApiError(409, 'already exists')
        if not dev.upload_lock.acquire(blocking=False):
            raise ApiError(503, 'busy: one upload at a time')
        try:
            total, free = dev.space()
            if n > free:
                raise ApiError(507, 'card full')
            os.makedirs(os.path.dirname(r), exist_ok=True)
            tmp = os.path.join(os.path.dirname(r), '.websim-upload')
            self.consumed = True
            left = n
            rate = dev.args.rate * 1024
            t0 = time.time()
            with open(tmp, 'wb') as f:
                while left:
                    chunk = self.rfile.read(min(left, 64 * 1024))
                    if not chunk:
                        break
                    f.write(chunk)
                    left -= len(chunk)
                    if rate:
                        ahead = (n - left) / rate - (time.time() - t0)
                        if ahead > 0:
                            time.sleep(ahead)
            if left:
                os.remove(tmp)
                self.close_connection = True
                return
            os.replace(tmp, r)
        finally:
            dev.upload_lock.release()
        dev.touched()
        return self.send_json({'ok': True, 'path': p}, 201)

    def do_GET(self):
        self.route()

    do_HEAD = do_GET
    do_PUT = do_GET
    do_POST = do_GET
    do_DELETE = do_GET


def main():
    ap = argparse.ArgumentParser(description='Nucleo Sync device simulator')
    ap.add_argument('--root', default=os.path.join(PROJECT, 'run', 'websd'))
    ap.add_argument('--port', type=int, default=8090)
    ap.add_argument('--host', default='0.0.0.0')
    ap.add_argument('--name', default='Nucleo')
    ap.add_argument('--accent', default='#FF5A1F')
    ap.add_argument('--total', type=int, default=2048, help='card size in MB')
    ap.add_argument('--sd', default='ready', choices=('ready', 'absent', 'pending'))
    ap.add_argument('--sta', action='store_true', help='report the saved home Wi-Fi as the current network')
    ap.add_argument('--lag', type=float, default=1.0)
    ap.add_argument('--latency', type=int, default=0)
    ap.add_argument('--rate', type=int, default=0, help='upload speed limit in KB/s (0 = none)')
    ap.add_argument('--spotify-state', default='', help='comma list: remote,free,offline,speaker,playing,failed,disabled')
    ap.add_argument('--samples', default=None)
    ap.add_argument('--reports', default=None, help='folder for POST /__report (tests)')
    ap.add_argument('--quiet', action='store_true')
    ap.add_argument('--ip', default='', help="device address to report (default: this Mac's)")
    args = ap.parse_args()
    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    srv.daemon_threads = True
    srv.dev = Device(args)
    print(f'Nucleo Sync simulator: http://127.0.0.1:{args.port}/  (LAN: http://{host_ip()}:{args.port}/)')
    print(f'SD root: {srv.dev.root}')
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
