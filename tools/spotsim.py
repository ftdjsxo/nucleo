#!/usr/bin/env python3
"""Simulatore delle API Web di Spotify per provare l'app Spotify di Nucleo senza un account.

  python3 tools/spotsim.py [--port 8099] [--cover FILE.jpg ...]

La build di prova punta qui: idf.py -B os/build-spotmock -D NUCLEO_SPOTIFY_MOCK=http://10.0.2.2:8099
(10.0.2.2 e' il Mac visto dalla rete dell'emulatore). Risponde come api.spotify.com per le chiamate
che usa Nucleo: token, stato del lettore, dispositivi, play/pausa, successivo/precedente, salto,
volume, trasferimento. Solo libreria standard.
"""
import argparse
import json
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

TRACKS = [
    ("Gymnopédie No. 1", ["Erik Satie"], "Trois Gymnopédies", 183600),
    ("Clair de Lune", ["Claude Debussy"], "Suite bergamasque", 302000),
    ("Nocturne Op. 9 No. 2", ["Frédéric Chopin", "Arthur Rubinstein"], "Nocturnes", 262000),
]
DEVICES = [
    {"id": "dev-mac", "name": "Studio\u2019s MacBook Pro", "type": "Computer", "volume_percent": 64, "supports_volume": True},
    {"id": "dev-phone", "name": "iPhone", "type": "Smartphone", "volume_percent": 80, "supports_volume": True},
    {"id": "dev-speaker", "name": "Living Room", "type": "Speaker", "volume_percent": 35, "supports_volume": True},
]

PLAYLISTS = [
    {"id": "pl-calm", "name": "Calm Piano", "owner": "Ada", "img": 0, "tracks": [0, 2]},
    {"id": "pl-impr", "name": "Impressionisti per lo studio", "owner": "Ada", "img": 1, "tracks": [1, 0]},
    {"id": "pl-night", "name": "Night Run", "owner": "Spotify", "img": 2, "tracks": [2, 1, 0]},
]

lock = threading.Lock()
state = {"track": 0, "playing": True, "pos": 42000, "at": time.time(), "device": 0, "covers": [], "thumbs": [],
         "limit_me": 0, "limit_until": 0.0, "flaky": False, "cut": set()}


def now_pos():
    p = state["pos"] + ((time.time() - state["at"]) * 1000 if state["playing"] else 0)
    dur = TRACKS[state["track"]][3]
    if p >= dur:
        state["track"] = (state["track"] + 1) % len(TRACKS)
        state["pos"], state["at"] = 0, time.time()
        p = 0
    return int(p)


def player_json(host):
    t = TRACKS[state["track"]]
    d = dict(DEVICES[state["device"]], is_active=True, is_restricted=False)
    return {
        "device": d, "shuffle_state": False, "repeat_state": "off", "progress_ms": now_pos(), "is_playing": state["playing"],
        "context": {"uri": state.get("context", "")} if state.get("context") else None,
        "item": {
            "name": t[0], "uri": "spotify:track:sim%d" % state["track"], "duration_ms": t[3],
            "artists": [{"name": a} for a in t[1]],
            "album": {"name": t[2], "images": [
                {"url": "http://%s/img/%d-640.jpg" % (host, state["track"]), "width": 640, "height": 640},
                {"url": "http://%s/img/%d-300.jpg" % (host, state["track"]), "width": 300, "height": 300},
                {"url": "http://%s/img/%d-64.jpg" % (host, state["track"]), "width": 64, "height": 64}]},
        },
    }


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *a):
        sys.stderr.write("spotsim: " + fmt % a + "\n")

    def send(self, code, obj=None, ctype="application/json", raw=None):
        body = raw if raw is not None else (json.dumps(obj).encode() if obj is not None else b"")
        self.send_response(code)
        if body:
            self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def send_image(self, data):
        """un JPEG come il server delle immagini: anche a pezzi (Range: bytes=N-, risposta 206). Con --flaky
        il primo invio intero di ogni immagine si interrompe a meta' (la connessione cade), per provare la ripresa"""
        rng = self.headers.get("Range", "")
        start = 0
        if rng.startswith("bytes=") and rng[6:].rstrip("-").isdigit():
            start = int(rng[6:].rstrip("-"))
            if start >= len(data):
                self.send_response(416)
                self.send_header("Content-Range", "bytes */%d" % len(data))
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            self.send_response(206)
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, len(data) - 1, len(data)))
        else:
            self.send_response(200)
        self.send_header("Content-Type", "image/jpeg")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(len(data) - start))
        self.end_headers()
        key = self.path
        if state["flaky"] and start == 0 and key not in state["cut"] and len(data) > 4096:
            state["cut"].add(key)
            self.wfile.write(data[:len(data) // 2])
            self.wfile.flush()
            self.close_connection = True
            sys.stderr.write("spotsim: %s interrotta a %d byte\n" % (key, len(data) // 2))
            return
        self.wfile.write(data[start:])

    def send_429(self, secs):
        body = json.dumps({"error": {"status": 429, "message": "API rate limit exceeded"}}).encode()
        self.send_response(429)
        self.send_header("Retry-After", str(secs))
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n) if n else b""

    def authed(self):
        if self.headers.get("Authorization", "").startswith("Bearer sim-"):
            return True
        self.send(401, {"error": {"status": 401, "message": "The access token expired"}})
        return False

    def do_GET(self):
        u = urlparse(self.path)
        host = self.headers.get("Host", "10.0.2.2:8099")
        if u.path.startswith("/thumb/"):
            if not u.path.endswith("ab67616d0000b273" * 10):
                return self.send(404, {"error": "truncated URL"})
            with open(state["thumbs"][int(u.path.split("/")[2])], "rb") as f:
                return self.send_image(f.read())
        if u.path.startswith("/img/"):
            covers = state["covers"]
            i = int(u.path.split("/")[-1].split("-")[0]) if covers else 0
            if not covers:
                return self.send(404, {"error": "no cover"})
            with open(covers[i % len(covers)], "rb") as f:
                return self.send_image(f.read())
        if not self.authed():
            return
        if time.time() < state["limit_until"]:
            return self.send_429(5)
        with lock:
            if u.path == "/v1/me":
                if state["limit_me"] > 0:
                    state["limit_me"] -= 1
                    return self.send_429(2)
                return self.send(200, {"id": "sim-user", "display_name": "Ada", "product": "premium"})
            if u.path == "/v1/me/player":
                return self.send(200, player_json(host))
            if u.path == "/v1/me/tracks":
                return self.send(200, {"total": 128, "items": []})
            if u.path == "/v1/me/playlists":
                items = [{
                    "id": p["id"], "name": p["name"], "uri": "spotify:playlist:" + p["id"],
                    "owner": {"display_name": p["owner"]}, "tracks": {"total": len(p["tracks"]) * 17},
                    "images": [{"url": "http://%s/img/%d-60.jpg" % (host, p["img"]), "width": 60, "height": 60}]}
                    for p in PLAYLISTS]
                # copertine vere di Spotify (300x300 4:4:4, 225x300...) servite come miniature, senza misura
                for k, f in enumerate(state["thumbs"] * 6):
                    items.append({"id": "real%d" % k, "name": "Real cover %d" % (k + 1), "uri": "spotify:playlist:real%d" % k,
                                  "owner": {"display_name": "Ada"}, "tracks": {"total": 10 + k},
                                  # indirizzi lunghi come quelli dei mosaici veri (quasi 200 caratteri)
                                  "images": [{"url": "http://%s/thumb/%d/%s" % (host, k % len(state["thumbs"]), "ab67616d0000b273" * 10),
                                              "width": None,
                                              "height": None}]})
                return self.send(200, {"items": items[:49], "total": len(items)})
            if u.path == "/v1/me/player/devices":
                return self.send(200, {"devices": [dict(d, is_active=(i == state["device"]), is_restricted=False)
                                                   for i, d in enumerate(DEVICES)]})
        self.send(404, {"error": {"status": 404, "message": "not found"}})

    def do_POST(self):
        u = urlparse(self.path)
        b = self.body()
        if u.path == "/__limit":            # prove: 429 su tutto per N secondi
            state["limit_until"] = time.time() + float(parse_qs(u.query).get("s", ["10"])[0])
            return self.send(204)
        if u.path == "/api/token":
            q = parse_qs(b.decode())
            if q.get("grant_type") == ["refresh_token"] and q.get("refresh_token", [""])[0].startswith("sim"):
                return self.send(200, {"access_token": "sim-%d" % int(time.time()), "token_type": "Bearer",
                                       "expires_in": 3600, "scope": "user-read-playback-state"})
            return self.send(400, {"error": "invalid_grant"})
        if not self.authed():
            return
        with lock:
            now_pos()
            if u.path == "/v1/me/player/next":
                state["track"] = (state["track"] + 1) % len(TRACKS)
            elif u.path == "/v1/me/player/previous":
                state["track"] = (state["track"] - 1) % len(TRACKS)
            else:
                return self.send(404, {})
            state["pos"], state["at"] = 0, time.time()
        self.send(204)

    def do_PUT(self):
        u = urlparse(self.path)
        q = parse_qs(u.query)
        b = self.body()
        if not self.authed():
            return
        with lock:
            p = now_pos()
            if u.path == "/v1/me/player/play":
                ctx = json.loads(b or b"{}").get("context_uri", "")
                for pl in PLAYLISTS:
                    if ctx == "spotify:playlist:" + pl["id"]:
                        state["track"], p = pl["tracks"][0], 0
                state["context"] = ctx or state.get("context", "")
                state["playing"], state["pos"], state["at"] = True, p, time.time()
            elif u.path == "/v1/me/player/pause":
                state["playing"], state["pos"], state["at"] = False, p, time.time()
            elif u.path == "/v1/me/player/seek":
                state["pos"], state["at"] = int(q["position_ms"][0]), time.time()
            elif u.path == "/v1/me/player/volume":
                DEVICES[state["device"]]["volume_percent"] = int(q["volume_percent"][0])
            elif u.path == "/v1/me/player":
                ids = json.loads(b or b"{}").get("device_ids", [])
                for i, d in enumerate(DEVICES):
                    if ids and d["id"] == ids[0]:
                        state["device"] = i
                state["pos"], state["at"], state["playing"] = p, time.time(), True
            else:
                return self.send(404, {})
        self.send(204)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8099)
    ap.add_argument("--cover", nargs="*", default=[])
    ap.add_argument("--limit-me", type=int, default=0, help="quante volte /v1/me risponde 429 prima del profilo")
    ap.add_argument("--thumbs", nargs="*", default=[], help="JPEG da servire come copertine delle playlist")
    ap.add_argument("--flaky", action="store_true", help="il primo invio di ogni immagine si interrompe a meta'")
    a = ap.parse_args()
    state["covers"] = [c for c in a.cover if os.path.isfile(c)]
    state["limit_me"] = a.limit_me
    state["thumbs"] = [t for t in a.thumbs if os.path.isfile(t)]
    state["flaky"] = a.flaky
    print("spotsim: http://127.0.0.1:%d (dall'emulatore: http://10.0.2.2:%d), refresh token 'sim...'" % (a.port, a.port))
    ThreadingHTTPServer(("127.0.0.1", a.port), H).serve_forever()


if __name__ == "__main__":
    main()
