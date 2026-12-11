"""The family page's Mac side: what the front on the home server (server/family_front.py) asks the listener for.

The page itself faces the internet from another machine (the front, behind a Cloudflare Tunnel); this Mac is never
opened to the web. The front calls the listener's /family/* routes over the home network with a shared key
(personal.json "family": {"key": ...}, the same in the front's family.json) and, for a paired phone, that phone's
token. Everything that needs this Mac's state is here: the one-time pairing code (the bot's), the paired phones
(state.json "family", only the SHA-256 of a token), and turning a recording or a photo into what the toy plays/shows.

Routes (POST unless noted; all need X-Family-Key; all but pair need X-Family-Device: <the phone's token>):
  pair {code, label} -> {token} | 401     GET who -> {label}      GET state -> what the page shows
  heart {n}    voice (body: the recording, X-Audio-Type: demuxer)    photo (body: JPEG)    forget
  GET settings -> the parent page's settings (Oyuncak, Rutinler)    settings {patch} -> saved as from the parent page
"""
import hashlib
import hmac
import json
import re
import secrets
import subprocess
import time
from datetime import datetime
from pathlib import Path

import parent
import custom  # noqa: E402
import voicebot

LABEL_MAX = 24
VOICE_MAX = 2_000_000            # bytes of a browser recording (30 s of Opus or AAC is far less)
PHOTO_MAX = 1_000_000            # the page sends a 368x448 JPEG (~50 KB): this is a lot of slack
PHOTO_W, PHOTO_H = 368, 448      # core/unicorn.h SCREEN_W x SCREEN_H
PHOTO_BYTES = PHOTO_W * PHOTO_H * 2
MAX_PIXELS = 2_000_000           # a JPEG claiming more is refused before ffmpeg allocates for it
DEMUXERS = ("matroska", "ogg", "mov")
SETTINGS = ("lang", "volume", "brightness", "play_min", "break_min", "calm", "shake", "kid_bday",   # not the TV test:
            "routines", "questions", "wake_weekday", "wake_weekend", "bedtime", "holiday", "holiday_ranges")  # home only
T_NEW_WEB = "📱 Aile sayfasına yeni bir telefon eklendi: {label}. Siz değilseniz oyuncağın sayfasından çıkarın."


def log(text):
    print(f"{datetime.now():%Y-%m-%d %H:%M:%S} family: {text}", flush=True)


def token_hash(token):
    return hashlib.sha256(token.encode()).hexdigest()


def seen_epoch(iso):
    try:
        return int(datetime.fromisoformat(iso).timestamp())
    except (TypeError, ValueError):
        return None


def to_photo(jpeg, timeout=20):
    """A JPEG -> the toy's screen: 368x448, cropped to fill, RGB565 little-endian (core render's u16 values)."""
    if not jpeg.startswith(b"\xff\xd8\xff"):
        raise ValueError("not a JPEG")
    r = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-max_pixels", str(MAX_PIXELS),
                        "-f", "jpeg_pipe", "-i", "pipe:0",
                        "-vf", f"scale={PHOTO_W}:{PHOTO_H}:force_original_aspect_ratio=increase,crop={PHOTO_W}:{PHOTO_H}",
                        "-frames:v", "1", "-pix_fmt", "rgb565le", "-f", "rawvideo", "pipe:1"],
                       input=jpeg, capture_output=True, timeout=timeout)
    if r.returncode or len(r.stdout) != PHOTO_BYTES:
        raise ValueError("ffmpeg could not read it")
    return r.stdout


def forget(store, h):
    """Unpair a family-page phone (by its token's hash): from the phone itself or the parent page."""
    with store.lock:
        state = store.load()
        fam = state.setdefault("family", {})
        fam["devices"] = [d for d in fam.get("devices", []) if d["h"] != h]
        store.save(state)


class Family:
    def __init__(self, cfg, store, bot, routines=None):
        self.key = (cfg.get("family") or {}).get("key", "")
        self.store, self.bot, self.routines = store, bot, routines
        self.dir = Path(cfg["messages"])

    def device(self, token):
        """The paired phone with this token (its record), else None."""
        if not token or len(token) > 100:
            return None
        h = token_hash(token)
        with self.store.lock:
            for d in self.store.load().get("family", {}).get("devices", []):
                if hmac.compare_digest(d["h"], h):
                    return d
        return None

    def pair(self, code, label):
        """-> a new device token, or None (a wrong or spent code, counted like the bot's)."""
        if not self.bot.try_code(code):
            return None
        token = secrets.token_urlsafe(32)
        label = re.sub(r"[^\w .'-]", "", label, flags=re.UNICODE).strip()[:LABEL_MAX] or "Telefon"
        with self.store.lock:
            state = self.store.load()
            state.setdefault("family", {}).setdefault("devices", []).append(
                {"h": token_hash(token), "label": label, "since": int(time.time())})
            self.store.save(state)
        log(f"a phone paired: {label}")
        for chat in state.get("voice", {}).get("parents", []):   # an unexpected phone does not go unnoticed
            self.bot.say(chat, T_NEW_WEB.format(label=label))
        return token

    def summary(self):
        with self.store.lock:
            s = self.store.load()
        v, t = s.get("voice", {}), s.get("toy", {})
        msg, photo = v.get("msg") or {}, v.get("photo") or {}
        return {"message": ("dinlendi" if msg.get("replied") else "bekliyor") if msg else None,
                "hearts": (v.get("hearts") or {}).get("n", 0), "hearts_opened": v.get("hearts_opened"),
                "photo": ("görüldü" if photo.get("seen") else "bekliyor") if photo else None,
                "toy": {"last_seen": seen_epoch(t.get("last_seen")), "plugged": t.get("plugged"),
                        "battery": t.get("battery")}}

    def keep_photo(self, raw):
        self.dir.mkdir(parents=True, exist_ok=True)
        with self.store.lock:
            state = self.store.load()
            v = state.setdefault("voice", {})
            old = v.get("photo") or {}
            taken = {old.get("id"), v.get("toy_photo"), v.get("toy_photo_seen")}
            pid = next(i for i in iter(lambda: secrets.randbelow(0x7FFF) + 1, None) if i not in taken)
            f = self.dir / f"photo-{pid}.rgb"
            tmp = f.with_suffix(".tmp")
            tmp.write_bytes(raw)
            tmp.replace(f)
            v["photo"] = {"id": pid, "at": int(time.time()), "seen": False}
            self.store.save(state)
        if old.get("id"):
            (self.dir / f"photo-{old['id']}.rgb").unlink(missing_ok=True)
        return pid

    def route(self, h, op):
        """The listener's /family/<op> (h: its handler, for headers, body() and send())."""
        if not self.key or not hmac.compare_digest(h.headers.get("X-Family-Key", "").encode(), self.key.encode()):
            h.close_connection = True
            return h.send(404, {"error": "not found"})          # off, or not the front: as if it were not here
        if op == "pair":
            raw = h.body(2000)
            if raw is None:
                return
            try:
                req = json.loads(raw)
                code, label = str(req["code"]), str(req.get("label", ""))
            except (ValueError, KeyError, TypeError):
                return h.send(400, {"error": "json"})
            token = self.pair(code, label)
            return h.send(200, {"token": token}) if token else h.send(401, {"error": "code"})
        who = self.device(h.headers.get("X-Family-Device", ""))
        if not who:                        # before the body is read
            h.close_connection = True
            return h.send(401, {"error": "pair"})
        if op == "who":
            return h.send(200, {"label": who["label"]})
        if op == "state":
            return h.send(200, {"label": who["label"], **self.summary()})
        if op == "settings" and h.command == "GET":
            with self.store.lock:
                st = self.store.load()
            return h.send(200, {"settings": {k: st["settings"][k] for k in SETTINGS},
                                "pending": st["toy"].get("rev") != st["rev"],
                                "seen": seen_epoch(st["toy"].get("last_seen")), "langs": parent.LANGS,
                                "questions": [[k, parent._qlabel(k)] for k in parent.QKEYS], "hol_max": parent.HOL_MAX})
        if op == "settings":
            raw = h.body(8000)
            if raw is None:
                return
            try:
                patch = json.loads(raw)
                if not isinstance(patch, dict) or not set(patch) <= set(SETTINGS):
                    raise ValueError("unknown setting")
                with self.store.lock:
                    st = self.store.load()
                    if parent.page_change(st, patch):
                        self.store.save(st)
            except ValueError as e:
                return h.send(400, {"error": str(e)})
            log(f"settings from {who['label']}: {', '.join(sorted(patch))}")
            return h.send(200, {"ok": True})
        if op == "routines" and h.command == "GET":
            with self.store.lock:
                st = self.store.load()
            return h.send(200, custom.view(st, self.routines.busy()))
        if op == "routines":               # {"slot": n, "routine": {...} or null}
            raw = h.body(2000)
            if raw is None:
                return
            try:
                req = json.loads(raw)
                if not isinstance(req, dict):
                    raise ValueError("json")
                with self.store.lock:
                    st = self.store.load()
                    changed = custom.change(st, req.get("slot"), req.get("routine"))
                    if changed:
                        self.store.save(st)
            except ValueError as e:
                return h.send(400, {"error": str(e)})
            if changed:
                log(f"routine {req['slot'] + 1} {'deleted' if req.get('routine') is None else 'saved'} by {who['label']}")
                self.routines.kick()
            with self.store.lock:
                st = self.store.load()
            return h.send(200, custom.view(st, self.routines.busy()))
        if op == "forget":
            forget(self.store, who["h"])
            log(f"a phone unpaired itself: {who['label']}")
            return h.send(200, {"ok": True})
        if op == "heart":
            raw = h.body(200)
            if raw is None:
                return
            try:
                n = int(json.loads(raw)["n"])
            except (ValueError, KeyError, TypeError):
                return h.send(400, {"error": "json"})
            if not 1 <= n <= 50:
                return h.send(400, {"error": "n"})
            log(f"{n} hearts from {who['label']}")
            return h.send(200, {"ok": True, "hearts": self.bot.add_hearts(n)})
        if op == "voice":
            fmt = h.headers.get("X-Audio-Type", "")
            if fmt not in DEMUXERS:
                return h.send(415, {"error": "audio type"})
            data = h.body(VOICE_MAX)
            if data is None:
                return
            try:
                pack = voicebot.to_pack(data, fmt)
            except (ValueError, subprocess.TimeoutExpired) as e:
                log(f"voice failed: {type(e).__name__}")
                return h.send(422, {"error": "could not read the recording"})
            log(f"voice from {who['label']}")
            return h.send(200, {"ok": True, "id": self.bot.keep(pack, None, None)})
        if op == "photo":
            data = h.body(PHOTO_MAX)
            if data is None:
                return
            try:
                raw = to_photo(data)
            except (ValueError, subprocess.TimeoutExpired) as e:
                log(f"photo failed: {type(e).__name__}")
                return h.send(422, {"error": "could not read the photo"})
            log(f"photo from {who['label']}")
            return h.send(200, {"ok": True, "id": self.keep_photo(raw)})
        h.send(404, {"error": "not found"})


def photo_status(state, body):
    """Inside /v1/status (store lock held): what the reply adds for the photo."""
    v = state.setdefault("voice", {})
    have, seen = body.get("photo"), body.get("photo_seen")
    if type(have) is int and 0 <= have <= 0x7FFF:
        v["toy_photo"] = have
    if type(seen) is int and 0 <= seen <= 0x7FFF:
        v["toy_photo_seen"] = seen
    p = v.get("photo")
    if not p:
        return {}
    if type(seen) is int and seen == p["id"]:
        p["seen"] = True
    return {"photo": p["id"]} if have != p["id"] else {}


def photo_file(state, pid, msg_dir):
    p = state.get("voice", {}).get("photo") or {}
    f = Path(msg_dir) / f"photo-{p.get('id')}.rgb"
    return f.read_bytes() if p and p["id"] == pid and f.is_file() else None
