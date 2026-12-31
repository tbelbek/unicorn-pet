"""The family page's front: the only part of Unicorn Pet that faces the internet, on the home server (not the Mac).

Voice messages, hearts and photos for the toy from any phone, and the last ones it keeps. cloudflared on the same machine carries
https://<host> to 127.0.0.1:<port> here; this front serves the page and passes each action to the Mac's listener
(/family/*, server/family.py) over the home network with a shared key. Python's standard library only.

Who may use it: a phone paired once with the one-time code the parent page (or the bot's /kod) shows. Pairing
hands the phone a random 256-bit token in a __Host- cookie (Secure, HttpOnly, SameSite=Lax so a link from a chat app
opens it too: every POST is held to Origin; a year); the Mac
keeps only its SHA-256. Here: a request without the cookie is refused, and a big body is read only after the Mac
knew the token; every POST must come from the page itself (Origin); rate limits per phone and per address for
pairing; nothing is logged but the phone's name.

    ~/.config/unicorn-pet/family.json (mode 600): {"host": "<public hostname>", "mac": "http://<mac>:<listener port>",
                                                   "key": "<the Mac's personal.json family.key>", "port": 8767}
    python3 family_front.py           (server/deploy-family.sh installs it as a systemd user service)
"""
import hashlib
import json
import os
import re
import sys
import threading
import time
import urllib.error
import urllib.request
from collections import deque
from datetime import datetime
from http.cookies import SimpleCookie
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit

WEB = Path(__file__).resolve().parent / "family_web"
CONFIG = Path(os.environ.get("UNICORN_FAMILY", Path.home() / ".config" / "unicorn-pet" / "family.json"))
COOKIE = "__Host-dev"
TOKEN_S = 365 * 86400
VOICE_MAX, PHOTO_MAX, SMALL_MAX = 2_000_000, 1_000_000, 2000   # family.py's limits
RATE_N, RATE_S = 60, 600         # actions per phone (and pairing tries per address) per 10 minutes
AUDIO_TYPES = {"audio/webm": "matroska", "audio/ogg": "ogg", "audio/mp4": "mov", "audio/x-m4a": "mov",
               "audio/aac": "mov", "video/mp4": "mov", "video/webm": "matroska"}
STATIC = {"/": ("index.html", "text/html"), "/app.js": ("app.js", "text/javascript"),
          "/app.css": ("app.css", "text/css"), "/icon.svg": ("icon.svg", "image/svg+xml"),
          "/sw.js": ("sw.js", "text/javascript"), "/manifest.webmanifest": ("manifest.webmanifest", "application/manifest+json")}
CSP = ("default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' blob: data:; media-src 'self' blob:; "
       "connect-src 'self'; frame-ancestors 'none'; base-uri 'none'; form-action 'self'; object-src 'none'")


def log(text):
    print(f"{datetime.now():%Y-%m-%d %H:%M:%S} {text}", file=sys.stderr, flush=True)


class Front:
    def __init__(self, cfg):
        self.origin = "https://" + cfg["host"]
        self.mac, self.key = cfg["mac"].rstrip("/"), cfg["key"]
        self.rate, self.rate_lock = {}, threading.Lock()

    def allowed(self, who):
        now = time.time()
        with self.rate_lock:
            for k in [k for k, q in self.rate.items() if not q or now - q[-1] > RATE_S]:
                del self.rate[k]           # forgotten once quiet: strangers cannot grow this for ever
            q = self.rate.setdefault(who, deque())
            while q and now - q[0] > RATE_S:
                q.popleft()
            if len(q) >= RATE_N:
                return False
            q.append(now)
            return True

    def ask(self, method, op, token=None, body=None, headers=None, timeout=15):
        """The Mac's /family/<op> -> (status, JSON; the bytes of a voice or a photo); (503, ...) when it cannot be
        reached (asleep, away)."""
        h = {"X-Family-Key": self.key, **(headers or {})}
        if token:
            h["X-Family-Device"] = token
        req = urllib.request.Request(f"{self.mac}/family/{op}", data=body, method=method, headers=h)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                return r.status, r.read() if method == "GET" and op.startswith(("voice?", "photo?")) else json.load(r)
        except urllib.error.HTTPError as e:
            with e:
                try:
                    return e.code, json.load(e)
                except ValueError:
                    return e.code, {"error": "mac"}
        except (OSError, ValueError) as e:
            log(f"mac unreachable: {type(e).__name__}")
            return 503, {"error": "mac"}


class Handler(BaseHTTPRequestHandler):
    server_version = "unicorn-family"
    timeout = 20
    front = None

    def log_message(self, fmt, *args):     # never the cookie or a body; see note()
        pass

    def note(self, code, label=""):
        log(f"{self.command} {urlsplit(self.path).path} {code}" + (f" ({label})" if label else ""))

    def send(self, code, obj=None, body=None, ctype="application/json", headers=()):
        body = body if body is not None else json.dumps(obj, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype + ("; charset=utf-8" if ctype.startswith(("text", "application/json")) else ""))
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Security-Policy", CSP)
        self.send_header("Strict-Transport-Security", "max-age=31536000")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("Permissions-Policy", "microphone=(self), camera=(), geolocation=()")
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def refuse(self, code, error):
        self.close_connection = True       # a body we did not read must not be taken for the next request
        self.note(code)
        self.send(code, {"error": error})

    def token(self):
        c = SimpleCookie()
        try:
            c.load(self.headers.get("Cookie", ""))
        except Exception:  # noqa: BLE001  a malformed cookie header is just no cookie
            return None
        t = c[COOKIE].value if COOKIE in c else ""
        return t if 0 < len(t) <= 100 else None

    def body(self, limit):
        """The body (Content-Length or chunked, as a tunnel may send it), None when over the limit or broken."""
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            out = bytearray()
            while True:
                try:
                    n = int(self.rfile.readline(100).split(b";")[0].strip(), 16)
                except ValueError:
                    return None
                if n == 0:
                    while self.rfile.readline(1000).strip():   # trailers
                        pass
                    return bytes(out)
                if len(out) + n > limit:
                    return None
                out += self.rfile.read(n)
                self.rfile.readline(10)    # the chunk's CRLF
        try:
            n = int(self.headers.get("Content-Length", ""))
        except ValueError:
            return None
        return self.rfile.read(n) if 0 <= n <= limit else None

    def relay(self, code, obj):
        if code == 503:
            return self.send(503, {"error": "mac"})
        self.send(code, obj if code == 200 else {"error": obj.get("error", "?")})

    def do_GET(self):
        path = urlsplit(self.path).path
        if path in STATIC:
            name, ctype = STATIC[path]
            return self.send(200, body=(WEB / name).read_bytes(), ctype=ctype)
        if path in ("/api/state", "/api/settings", "/api/routines", "/api/wifi"):
            t = self.token()
            if not t:
                return self.send(401, {"error": "pair"})
            return self.relay(*self.front.ask("GET", path[5:], t))
        if path in ("/api/voice", "/api/photo"):
            m, t = re.fullmatch(r"id=([0-9]{1,5})", urlsplit(self.path).query), self.token()
            if not t:
                return self.send(401, {"error": "pair"})
            if not m:
                return self.send(400, {"error": "id"})
            code, got = self.front.ask("GET", f"{path[5:]}?id={m[1]}", t, timeout=60)
            if code != 200:
                return self.relay(code, got)
            return self.send(200, body=got, ctype="audio/mpeg" if path == "/api/voice" else "image/jpeg")
        self.send(404, {"error": "not found"})

    def do_POST(self):
        path = urlsplit(self.path).path
        f = self.front
        if self.headers.get("Origin") != f.origin:
            return self.refuse(403, "origin")   # only the page itself (a missing Origin too)
        if path == "/api/pair":
            if not f.allowed("pair:" + self.headers.get("CF-Connecting-IP", self.client_address[0])):
                return self.refuse(429, "slow down")
            raw = self.body(SMALL_MAX)
            if raw is None:
                return self.refuse(413, "size")
            code, obj = f.ask("POST", "pair", body=raw, headers={"Content-Type": "application/json"})
            self.note(code)
            if code != 200:
                return self.relay(code, obj)
            return self.send(200, {"ok": True}, headers=[(
                "Set-Cookie", f"{COOKIE}={obj['token']}; Path=/; Max-Age={TOKEN_S}; Secure; HttpOnly; SameSite=Lax")])
        op = {"/api/heart": "heart", "/api/voice": "voice", "/api/photo": "photo", "/api/forget": "forget",
              "/api/settings": "settings", "/api/routines": "routines", "/api/push": "push",
              "/api/wifi": "wifi"}.get(path)
        if not op:
            return self.refuse(404, "not found")
        t = self.token()
        if not t:
            return self.refuse(401, "pair")
        if not f.allowed(hashlib.sha256(t.encode()).hexdigest()):
            return self.refuse(429, "slow down")
        code, who = f.ask("GET", "who", t)    # a phone the Mac knows, before any body is read
        if code != 200:
            self.close_connection = True
            self.note(code)
            return self.relay(code, who)
        headers, limit, timeout = {"Content-Type": "application/json"}, SMALL_MAX * (4 if op == "settings" else 1), 15
        if op == "voice":
            fmt = AUDIO_TYPES.get(self.headers.get("Content-Type", "").split(";")[0].strip().lower())
            if not fmt:
                return self.refuse(415, "audio type")
            headers, limit, timeout = {"Content-Type": "application/octet-stream", "X-Audio-Type": fmt}, VOICE_MAX, 60
        elif op == "photo":
            if self.headers.get("Content-Type", "").split(";")[0].strip().lower() != "image/jpeg":
                return self.refuse(415, "jpeg only")
            headers, limit, timeout = {"Content-Type": "image/jpeg"}, PHOTO_MAX, 40
        raw = self.body(limit)
        if raw is None or (op != "forget" and not raw):
            return self.refuse(413, "size")
        code, obj = f.ask("POST", op, t, body=raw, headers=headers, timeout=timeout)
        self.note(code, who.get("label", ""))
        extra = [("Set-Cookie", f"{COOKIE}=; Path=/; Max-Age=0; Secure; HttpOnly; SameSite=Lax")] \
            if op == "forget" and code == 200 else []
        if code == 200:
            return self.send(200, obj, headers=extra)
        self.relay(code, obj)


class Server(ThreadingHTTPServer):
    daemon_threads = True


def serve(cfg, port=None):
    Handler.front = Front(cfg)
    return Server(("127.0.0.1", cfg.get("port", 8767) if port is None else port), Handler)


def main():
    cfg = json.loads(CONFIG.read_text())
    srv = serve(cfg)
    log(f"family front on 127.0.0.1:{srv.server_address[1]} -> the Mac's listener")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
