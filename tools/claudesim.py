#!/usr/bin/env python3
"""Simulatore della Messages API di Claude per provare l'app Claude di Nucleo senza una chiave vera.

  python3 tools/claudesim.py [--port 8098] [--flaky] [--spaces]

L'app di prova punta qui se compilata con NUCLEO_SDK_CFLAGS='-DCLAUDE_API="http://10.0.2.2:8098"'
(10.0.2.2 e' il Mac visto dalla rete dell'emulatore). Risponde a:
  GET  /v1/models        200 con una chiave "sk-ant-..." (tranne "sk-ant-bad..."), se no 401
  POST /v1/messages      lo stream SSE di una risposta: un blocco di ragionamento con una firma lunga
                         (signature_delta in un pezzo solo, come fa l'API), poi il testo a pezzi con
                         accenti, virgolette, a capo e un'emoji (coppia surrogata)
Controlla ogni richiesta: JSON valido, intestazioni, ruoli alterni, ultimo messaggio dell'utente, e che
i blocchi di ragionamento delle risposte di prima tornino invariati (la firma che aveva mandato).
Con --flaky la seconda risposta si interrompe a meta'. Solo libreria standard.

Le app (menu > New app): una richiesta con le istruzioni di NFScriptGuide come system riceve un'app in
NucleoScript (tools/nscript/examples/dice.js, o --app FILE). Con --app-bug la prima versione chiama una
funzione che non c'e': il dispositivo la prova, trova l'errore e chiede la correzione, che arriva giusta.
"""
import argparse
import hashlib
import json
import os
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

state = {"turn": 0, "flaky": False, "spaces": False, "sigs": {}, "errors": 0, "app": None, "app_bug": False}
GUIDE_START = "You write apps for Nucleo"


def signature(turn):
    # lunga come le firme vere dei blocchi di ragionamento: l'app non deve tenerla intera in RAM
    seed = hashlib.sha256(b"turn%d" % turn).hexdigest()
    return (seed * 60)[:3600]


def problem(msg):
    state["errors"] += 1
    sys.stderr.write("claudesim: ERRORE " + msg + "\n")
    return msg


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *a):
        sys.stderr.write("claudesim: " + fmt % a + "\n")

    def send_json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def key_ok(self):
        k = self.headers.get("x-api-key", "")
        if not k.startswith("sk-ant-") or k.startswith("sk-ant-bad"):
            self.send_json(401, {"type": "error", "error": {"type": "authentication_error", "message": "invalid x-api-key"}})
            return False
        if self.headers.get("anthropic-version") != "2026-10-21":
            self.send_json(400, {"type": "error", "error": {"type": "invalid_request_error",
                                                            "message": problem("anthropic-version mancante o diversa")}})
            return False
        return True

    def do_GET(self):
        if self.path.startswith("/v1/models"):
            if self.key_ok():
                self.send_json(200, {"data": [{"type": "model", "id": "claude-opus-5-5", "display_name": "Claude Opus 5.5"}],
                                     "has_more": False})
            return
        self.send_json(404, {"error": "not found"})

    def check(self, req):
        if not isinstance(req.get("messages"), list) or not req["messages"]:
            return problem("messages vuoto")
        if req.get("stream") is not True:
            return problem("stream non true")
        msgs = req["messages"]
        for i, m in enumerate(msgs):
            if m.get("role") != ("user" if i % 2 == 0 else "assistant"):
                return problem("ruoli non alterni al messaggio %d" % i)
        if msgs[-1]["role"] != "user":
            return problem("l'ultimo messaggio non e' dell'utente")
        # le risposte di prima: il ragionamento torna com'era (firma compresa)
        for i, m in enumerate(msgs):
            if m["role"] != "assistant":
                continue
            turn = i // 2 + 1
            blocks = m["content"]
            th = [b for b in blocks if b.get("type") == "thinking"]
            if not th or th[0].get("signature") != state["sigs"].get(turn, signature(turn)):
                return problem("ragionamento del turno %d non rimandato invariato" % turn)
            if not any(b.get("type") == "text" for b in blocks):
                return problem("testo del turno %d mancante" % turn)
        return None

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n)
        if self.path != "/v1/messages":
            return self.send_json(404, {"error": "not found"})
        if not self.key_ok():
            return
        try:
            req = json.loads(raw)
        except Exception as e:
            err = problem("corpo non JSON: %s (%d byte)" % (e, len(raw)))
            return self.send_json(400, {"type": "error", "error": {"type": "invalid_request_error", "message": err}})
        err = self.check(req)
        if err:
            return self.send_json(400, {"type": "error", "error": {"type": "invalid_request_error", "message": err}})
        turn = len(req["messages"]) // 2 + 1
        question = req["messages"][-1]["content"]
        making_app = str(req.get("system", "")).startswith(GUIDE_START)
        if making_app:
            if req.get("max_tokens", 0) < 8000:
                problem("max_tokens troppo basso per un'app")
            if turn == 1 and not question.startswith("Write this app: "):
                problem("la prima richiesta di un'app non comincia con 'Write this app: '")
            if turn > 1 and "couldn't run" not in question:
                problem("la richiesta di correzione non riporta l'errore")
            sys.stderr.write("claudesim: app, giro %d, system di %d caratteri\n" % (turn, len(req["system"])))
        sys.stderr.write("claudesim: turno %d, modello %s, %d messaggi, %d byte: %r\n" %
                         (turn, req.get("model"), len(req["messages"]), len(raw), question))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Transfer-Encoding", "chunked")    # come l'API vera: lo stream a pezzi
        self.end_headers()

        def chunk(b):
            self.wfile.write(b"%x\r\n%s\r\n" % (len(b), b))
            self.wfile.flush()

        def ev(name, obj):
            # compatto come l'API vera; con --spaces come json.dumps di base (l'app deve reggere tutti e due)
            data = json.dumps(obj) if state["spaces"] else json.dumps(obj, separators=(",", ":"))
            chunk(("event: %s\ndata: %s\n\n" % (name, data)).encode())

        sig = signature(turn)
        state["sigs"][turn] = sig
        ev("message_start", {"type": "message_start", "message": {
            "id": "msg_sim%d" % turn, "type": "message", "role": "assistant", "model": req.get("model"), "content": [],
            "stop_reason": None, "usage": {"input_tokens": len(raw) // 4, "output_tokens": 1}}})
        ev("content_block_start", {"type": "content_block_start", "index": 0,
                                   "content_block": {"type": "thinking", "thinking": "", "signature": ""}})
        ev("content_block_delta", {"type": "content_block_delta", "index": 0,
                                   "delta": {"type": "signature_delta", "signature": sig}})
        ev("content_block_stop", {"type": "content_block_stop", "index": 0})
        ev("ping", {"type": "ping"})
        ev("content_block_start", {"type": "content_block_start", "index": 1,
                                   "content_block": {"type": "text", "text": ""}})
        if making_app:
            code = state["app"]
            if state["app_bug"] and turn == 1:
                code = code.replace("clear();", "clearScreen();", 1)     # una funzione che non c'e'
            text = "NAME: Dice\nICON: 00 3E 22 2A 22 3E 00\n```js\n" + code + "```\n"
        else:
            text = ("Turno %d. Hai scritto: \"%s\".\nEcco un po' di testo con accenti: perché è così? Città, più, "
                    "virgolette “curve” e un’apostrofo… emoji 😀 fine.\n" % (turn, question))
        step = 40 if making_app else 7
        parts = [text[i:i + step] for i in range(0, len(text), step)]
        for i, p in enumerate(parts):
            if state["flaky"] and turn == 2 and i == len(parts) // 2:
                sys.stderr.write("claudesim: stream interrotto a meta' (--flaky)\n")
                self.close_connection = True
                return
            ev("content_block_delta", {"type": "content_block_delta", "index": 1,
                                       "delta": {"type": "text_delta", "text": p}})
            time.sleep(0.01 if making_app else 0.03)
        ev("content_block_stop", {"type": "content_block_stop", "index": 1})
        ev("message_delta", {"type": "message_delta", "delta": {"stop_reason": "end_turn", "stop_sequence": None},
                             "usage": {"output_tokens": len(text) // 4}})
        ev("message_stop", {"type": "message_stop"})
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()
        self.close_connection = True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8098)
    ap.add_argument("--flaky", action="store_true")
    ap.add_argument("--spaces", action="store_true", help="JSON con gli spazi dopo : e ,")
    ap.add_argument("--app", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "nscript", "examples",
                                                   "dice.js"), help="l'app NucleoScript da mandare")
    ap.add_argument("--app-bug", action="store_true", help="la prima versione dell'app ha un errore")
    a = ap.parse_args()
    state["app"] = open(a.app).read()
    state["app_bug"] = a.app_bug
    state["flaky"] = a.flaky
    state["spaces"] = a.spaces
    ThreadingHTTPServer(("0.0.0.0", a.port), H).serve_forever()


if __name__ == "__main__":
    main()
