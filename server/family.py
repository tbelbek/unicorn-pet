"""The family page's Mac side: what the front on the home server (server/family_front.py) asks the listener for.

The page itself faces the internet from another machine (the front, behind a Cloudflare Tunnel); this Mac is never
opened to the web. The front calls the listener's /family/* routes over the home network with a shared key
(personal.json "family": {"key": ...}, the same in the front's family.json) and, for a paired phone, that phone's
token. Everything that needs this Mac's state is here: the one-time pairing code (the bot's), the paired phones
(state.json "family", only the SHA-256 of a token), and turning a recording or a photo into what the toy plays/shows.

Routes (POST unless noted; all need X-Family-Key; all but pair need X-Family-Device: <the phone's token>):
  pair {code, label} -> {token} | 401     GET who -> {label}      GET state -> what the page shows
  heart {n}    voice (body: the recording, X-Audio-Type: demuxer)    photo (body: JPEG)    forget
  GET voice?id= -> MP3    GET photo?id= -> JPEG: one the toy keeps (the ids are in state), whoever sent it
  GET settings -> the parent page's settings (Oyuncak, Rutinler)    settings {patch} -> saved as from the parent page
  GET routines / routines {slot, routine} (custom.py)    push {subscription} -> this phone's notifications (push.py)
  GET wifi / wifi {add, pass} | {del} -> the toy's WiFi networks (wifi.py)
"""
import functools
import hashlib
import hmac
import json
import re
import secrets
import struct
import subprocess
import threading
import time
from datetime import date, datetime, timedelta
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

import parent
import custom  # noqa: E402
import push  # noqa: E402
import wifi  # noqa: E402
import voicebot
from voicebot import KEEP_MSGS, held, kept, push_kept, voice

LABEL_MAX = 24
VOICE_MAX = 2_000_000            # bytes of a browser recording (30 s of Opus or AAC is far less)
PHOTO_MAX = 1_000_000            # the page sends a 368x448 JPEG (~50 KB): this is a lot of slack
PHOTO_W, PHOTO_H = 368, 448      # core/unicorn.h SCREEN_W x SCREEN_H
PHOTO_BYTES = PHOTO_W * PHOTO_H * 2
KEEP_PHOTOS = 9                  # and PHOTOS there
MAX_PIXELS = 2_000_000           # a JPEG claiming more is refused before ffmpeg allocates for it
DEMUXERS = ("matroska", "ogg", "mov")
SETTINGS = ("lang", "volume", "brightness", "play_min", "break_min", "calm", "shake", "kid_bday", "zone",
            "routines", "questions", "wake_weekday", "wake_weekend", "bedtime", "holiday", "holiday_ranges",
            *parent.TOY_FIRST)
MARK = {"yes": "✓", "tap_yes": "✓", "said": "✓", "no": "✗", "tap_no": "✗", "unclear": "?", "silent": "—"}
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


def week(state, today=None):
    """Her last 7 days for the page: a mark and a time per question, never words or sounds (those stay at home)."""
    out = []
    for i in range(7):
        d = ((today or date.today()) - timedelta(days=i)).isoformat()
        day = state["days"].get(d) or {}
        out.append({"date": d, "stars": day.get("stars"),
                    "answers": {a["q"]: [MARK.get(a["a"], "?"), a["t"]] for a in day.get("answers", [])
                                if a["q"] in parent.TABLE_KEYS}})
    return {"days": out, "rows": [[k, parent._qlabel(k)] for k in parent.TABLE_KEYS]}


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


def _ffmpeg(args, data, timeout=20):
    r = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", *args, "pipe:1"], input=data,
                       capture_output=True, timeout=timeout)
    if r.returncode or not r.stdout:
        raise ValueError("ffmpeg could not read it")
    return r.stdout


@functools.lru_cache(maxsize=KEEP_MSGS)
def voice_web(pack):
    """A message's pack -> MP3 (not every phone's browser plays the toy's Ogg Opus)."""
    try:
        clips, _ = voice.unpack(pack)
    except (AssertionError, struct.error):
        raise ValueError("not a pack") from None
    return _ffmpeg(["-f", "ogg", "-i", "pipe:0", "-c:a", "libmp3lame", "-b:a", "64k", "-f", "mp3"], clips[0])


@functools.lru_cache(maxsize=KEEP_PHOTOS)
def photo_web(raw):
    """A photo as the toy shows it -> JPEG."""
    return _ffmpeg(["-f", "rawvideo", "-pix_fmt", "rgb565le", "-s", f"{PHOTO_W}x{PHOTO_H}", "-i", "pipe:0",
                    "-frames:v", "1", "-q:v", "3", "-f", "mjpeg"], raw)


def forget(store, h):
    """Unpair a family-page phone (by its token's hash): from the phone itself or the parent page."""
    with store.lock:
        state = store.load()
        fam = state.setdefault("family", {})
        fam["devices"] = [d for d in fam.get("devices", []) if d["h"] != h]
        store.save(state)


class Family:
    def __init__(self, cfg, store, bot, routines=None, vapid=None):
        self.key = (cfg.get("family") or {}).get("key", "")
        self.vapid = vapid                 # push.py's key (None: no notifications, no cryptography package)
        self.host = (cfg.get("family") or {}).get("host", "")
        self.store, self.bot, self.routines = store, bot, routines
        self.dir = Path(cfg["messages"])
        self.web_lock = threading.Lock()   # one conversion at a time: a page asks for a dozen at once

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
        label = {d["h"]: d["label"] for d in s.get("family", {}).get("devices", [])}
        return {"message": ("dinlendi" if msg.get("replied") else "bekliyor") if msg else None,
                "hearts": (v.get("hearts") or {}).get("n", 0), "hearts_opened": v.get("hearts_opened"),
                "photo": ("görüldü" if photo.get("seen") else "bekliyor") if photo else None,
                "photo_hearts": photo.get("total", 0),
                "messages": [{"id": m["id"], "by": m.get("by") or "", "at": m.get("at"), "heard": bool(m.get("replied"))}
                             for m in kept(v, "msg")],
                "photos": [{"id": p["id"], "by": label.get(p.get("by"), ""), "at": p.get("at"),
                            "seen": bool(p.get("seen")), "hearts": p.get("total", 0)} for p in kept(v, "photo")],
                "push_key": push.b64u(push.raw_public(self.vapid)) if self.vapid else None,
                "toy": {"last_seen": seen_epoch(t.get("last_seen")), "plugged": t.get("plugged"),
                        "battery": t.get("battery")}}

    def notify_hearts(self, news, background=True):
        """news: photo_hearts()'s (subscription, total, photo id). Sent on a thread; a subscription the push service
        says is gone (404/410) is forgotten."""
        sub, total, pid = news

        def go():
            msg = {"title": "🦄 Unicorn", "body": f"Fotoğrafınıza {total} kalp geldi ❤️", "tag": f"photo-{pid}"}
            st = push.send(self.vapid, sub, msg, f"https://{self.host}" if self.host else "mailto:unicorn@invalid",
                           topic=f"photo{pid}")
            log(f"photo hearts ({total}) to a phone: {st}")
            if st in (404, 410):
                with self.store.lock:
                    state = self.store.load()
                    for d in state.get("family", {}).get("devices", []):
                        if d.get("push") and d["push"]["endpoint"] == sub["endpoint"]:
                            d["push"] = None
                    self.store.save(state)
        if not self.vapid:
            return
        if background:
            threading.Thread(target=go, daemon=True).start()
        else:
            go()

    def keep_photo(self, raw, by=None):
        self.dir.mkdir(parents=True, exist_ok=True)
        with self.store.lock:
            state = self.store.load()
            v = state.setdefault("voice", {})
            taken = {p["id"] for p in kept(v, "photo")} | {v.get("toy_photo"), v.get("toy_photo_seen"), *v.get("toy_photos", [])}
            pid = next(i for i in iter(lambda: secrets.randbelow(0x7FFF) + 1, None) if i not in taken)
            f = self.dir / f"photo-{pid}.rgb"
            tmp = f.with_suffix(".tmp")
            tmp.write_bytes(raw)
            tmp.replace(f)
            gone = push_kept(v, "photo", {"id": pid, "at": int(time.time()), "seen": False, "by": by}, KEEP_PHOTOS)
                                           # by: the sender's hash
            self.store.save(state)
        for p in gone:
            (self.dir / f"photo-{p['id']}.rgb").unlink(missing_ok=True)
        return pid

    def media(self, h, op):
        """GET voice / photo ?id=: one of the kept ones, as a browser plays or shows it."""
        try:
            i = int(parse_qs(urlsplit(h.path).query).get("id", [""])[0])
        except ValueError:
            return h.send(400, {"error": "id"})
        with self.store.lock:
            st = self.store.load()
            data = self.bot.message(st, i) if op == "voice" else photo_file(st, i, self.dir)
        if data is None:
            return h.send(404, {"error": "gone"})
        try:
            with self.web_lock:
                out = voice_web(data) if op == "voice" else photo_web(data)
        except (ValueError, subprocess.TimeoutExpired) as e:
            log(f"{op} to the page failed: {type(e).__name__}")
            return h.send(422, {"error": "unreadable"})
        h.send(200, body=out, ctype="audio/mpeg" if op == "voice" else "image/jpeg")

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
        if op in ("voice", "photo") and h.command == "GET":
            return self.media(h, op)
        if op == "settings" and h.command == "GET":
            with self.store.lock:
                st = self.store.load()
            return h.send(200, {"settings": {k: st["settings"][k] for k in SETTINGS if k in st["settings"]},
                                "pending": st["toy"].get("rev") != st["rev"],
                                "seen": seen_epoch(st["toy"].get("last_seen")), "langs": parent.LANGS,
                                "zones": list(parent.ZONES.items()), "lamp": list(parent.LAMP.items()),
                                "questions": [[k, parent._qlabel(k)] for k in parent.QKEYS], "hol_max": parent.HOL_MAX,
                                "week": week(st),
                                "toy": {k: st["toy"].get(k) for k in ("battery", "plugged", "fw", "love")}})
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
        if op == "wifi" and h.command == "GET":
            with self.store.lock:
                return h.send(200, wifi.view(self.store.load()))
        if op == "wifi":                   # {"add": ssid, "pass": p} | {"del": ssid} | {"cancel": ssid}; never logged
            raw = h.body(1000)
            if raw is None:
                return
            try:
                req = json.loads(raw)
                with self.store.lock:
                    st = self.store.load()
                    wifi.change(st, req)
                    self.store.save(st)
                    view = wifi.view(st)
            except ValueError as e:
                return h.send(400, {"error": str(e)})
            what = "added" if "add" in req else "forgotten" if "del" in req else "taken back"
            log(f"wifi: a network {what} by {who['label']}")
            return h.send(200, view)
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
            return h.send(200, {"ok": True, "id": self.bot.keep(pack, None, None, who["label"])})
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
            return h.send(200, {"ok": True, "id": self.keep_photo(raw, who["h"])})
        if op == "push":                   # {"subscription": PushSubscription.toJSON()} or null to stop
            raw = h.body(4000)
            if raw is None:
                return
            if not self.vapid:
                return h.send(503, {"error": "push"})
            try:
                sub = json.loads(raw).get("subscription")
                sub = push.check(sub) if sub is not None else None
            except (ValueError, AttributeError, TypeError):
                return h.send(400, {"error": "subscription"})
            with self.store.lock:
                st = self.store.load()
                for d in st.get("family", {}).get("devices", []):
                    if d["h"] == who["h"]:
                        d["push"] = sub
                self.store.save(st)
            return h.send(200, {"ok": True})
        h.send(404, {"error": "not found"})


def photo_hearts(state, body):
    """Inside /v1/status (store lock held): her taps on the photos since the last report. The toy counts in RAM,
    so a count that went down is a restart: what it has now is all new. Returns [(sender's push subscription,
    total so far, photo id)], one for each photo with news for a sender who turned notifications on."""
    toy = held(body, "photos")
    if toy is None:                        # older firmware: the newest one only
        toy = {body.get("photo"): {"hearts": body.get("photo_hearts")}}
    news = []
    for p in kept(state.get("voice") or {}, "photo"):
        n = toy.get(p["id"], {}).get("hearts")
        last = p.get("last", 0)
        if type(n) is not int or not 0 <= n <= 9999 or n == last:
            continue
        new = n - last if n > last else n
        p["last"], p["total"] = n, p.get("total", 0) + new
        sub = next((d.get("push") for d in state.get("family", {}).get("devices", []) if d["h"] == p.get("by")), None)
        if new and sub:
            news.append((sub, p["total"], p["id"]))
    return news


def photo_status(state, body):
    """Inside /v1/status (store lock held): what the reply adds for the photos."""
    v = state.setdefault("voice", {})
    toy, have, seen = held(body, "photos"), body.get("photo"), body.get("photo_seen")
    if toy is not None:
        v["toy_photos"] = list(toy)
    if type(have) is int and 0 <= have <= 0x7FFF:
        v["toy_photo"] = have
    if type(seen) is int and 0 <= seen <= 0x7FFF:
        v["toy_photo_seen"] = seen
    photos = kept(v, "photo")
    for p in photos:
        if (toy or {}).get(p["id"], {}).get("seen") is True or (type(seen) is int and seen == p["id"]):
            p["seen"] = True
    if toy is not None:                    # oldest first: the toy puts each at the front of its gallery
        new = [{"id": p["id"], "seen": bool(p.get("seen"))} for p in reversed(photos) if p["id"] not in toy]
        return {"photos": new} if new else {}
    return {"photo": photos[0]["id"]} if photos and have != photos[0]["id"] else {}   # older firmware


def photo_file(state, pid, msg_dir):
    f = Path(msg_dir) / f"photo-{pid}.rgb"
    return f.read_bytes() if any(p["id"] == pid for p in kept(state.get("voice", {}), "photo")) and f.is_file() else None
