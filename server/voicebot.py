"""The parents' voice messages to the toy, through a Telegram bot of their own (personal.json: voice_bot.token).

A parent pairs a phone once with the one-time code the parent page shows (Oyuncak tab, 10 minutes), then sends
a voice message (at most 30 s) to the bot. It becomes a one-clip UPO1 pack (tools/voice.py's format and Opus
settings) in the listener's data folder; the toy's next /v1/status reply offers it, the toy fetches
GET /v1/message and shows an envelope; when she has listened to it, her status says so and the bot answers
"Dinlendi" under the parent's message. The last KEEP_MSGS are kept, a newer one pushes the oldest out.

No child's name in anything the bot says: bot messages are not end-to-end encrypted. The token is part of every
Telegram URL, so errors are logged by kind only.
"""
import json
import secrets
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import voice  # noqa: E402  (OPUS settings, the pack format and its reader check)

MAX_FILE = 1_000_000        # bytes of Telegram's file: ~4 min of their voice notes, far over what we keep
MAX_S = 30                  # seconds kept (ffmpeg -t): the sender's app sets "duration", so it is not trusted
MAX_PACK = 96 * 1024        # fw/src/audio.h AUDIO_MESSAGE_MAX
PAIR_S = 600                # a pairing code lives 10 minutes
WRONG_MAX, WRONG_WINDOW_S = 20, 3600   # wrong codes from anyone, per hour: then codes are not even checked
MSG_ID_MAX = 0x7FFF         # core/unicorn.h
KEEP_MSGS = 3               # and VOICES there
BY_BYTES = 24               # and BY_MAX

T_PAIRED = "Eşleşti. Artık sesli mesaj gönderebilirsiniz (en fazla 30 saniye); oyuncağa iletirim."
T_NEW_PHONE = "Bilginize: yeni bir telefon bu bota eşleşti."
T_ASK_CODE = "Önce ebeveyn sayfasının Oyuncak sekmesindeki eşleştirme kodunu gönderin."
T_VOICE_ONLY = "Bana sesli mesaj gönderin (en fazla 30 saniye)."
T_TOO_BIG = "Bu mesaj çok uzun. En fazla 30 saniyelik bir sesli mesaj gönderin."
T_FAILED = "Mesaj işlenemedi, lütfen tekrar deneyin."
T_GOT = "Aldım, oyuncağa iletiyorum."
T_BATTERY = " Oyuncak şu an pilde: ekranı açılınca gelir."
T_HEARD = "Dinlendi ✓"
T_HEARTS_SENT = "❤️ {n} kalp gönderildi."
T_HEARTS_SEEN = "❤️ Kalpleriniz açıldı."
T_CODE = "Eşleştirme kodu: {code} (10 dakika geçerli, tek kullanımlık). Aile sayfasına ya da başka bir telefonda bu bota girin."
HEARTS_MAX = 999            # waiting at once; more are not counted


def log(text):
    print(f"voicebot: {text}", file=sys.stderr, flush=True)


DEMUXERS = {"ogg": "ogg", "matroska": "matroska", "mov": "mov"}   # the only containers ffmpeg is asked to read


def to_pack(data, fmt="ogg", timeout=30):
    """A voice note -> one-clip UPO1 pack: 16 kHz mono, loudness evened out, at most MAX_S. fmt: a DEMUXERS key
    (Telegram: ogg; browsers: matroska for webm, mov for Safari's mp4, read from a file: its index may be at the end)."""
    args = ["-t", str(MAX_S), "-ac", "1", "-ar", str(voice.RATE), "-af", "loudnorm=I=-16:TP=-1.5", *voice.OPUS, "pipe:1"]
    head = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", DEMUXERS[fmt]]
    if fmt == "mov":
        with tempfile.NamedTemporaryFile(suffix=".mp4") as f:
            f.write(data)
            f.flush()
            r = subprocess.run([*head, "-i", f.name, *args], capture_output=True, timeout=timeout)
    else:
        r = subprocess.run([*head, "-i", "pipe:0", *args], input=data, capture_output=True, timeout=timeout)
    if r.returncode or not r.stdout:
        raise ValueError("ffmpeg could not read it")
    try:
        voice.ogg_samples(r.stdout)        # what the toy's reader accepts
    except AssertionError as e:
        raise ValueError(f"not a stream the toy reads: {e}") from None
    pack = voice.pack([r.stdout], 1)
    if len(pack) > MAX_PACK:
        raise ValueError("too big for the toy")
    return pack


def kept(v, key):
    """state["voice"]'s messages ("msg") or photos ("photo"), newest first: v[key], then the older ones."""
    return [x for x in [v.get(key), *v.get(f"old_{key}s", [])] if x]


def push_kept(v, key, new, most):
    """new to the front. -> the ones that fell off (their files can go)."""
    all_ = [new, *kept(v, key)]
    v[key], v[f"old_{key}s"] = all_[0], all_[1:most]
    return all_[most:]


def held(body, key):
    """What the toy reports of "messages" / "photos": {id: its entry}, or None (older firmware: one id only)."""
    items = body.get(key)
    if not isinstance(items, list):
        return None
    return {x["id"]: x for x in items if isinstance(x, dict) and type(x.get("id")) is int}


class VoiceBot:
    background = True                      # sends on threads of their own (tests: in line, in order)
    retry_pause = 2                        # s before a dropped download is tried again

    def __init__(self, cfg, store, api=None, fetch=None, convert=to_pack):
        self.token = (cfg.get("voice_bot") or {}).get("token", "")
        self.dir = Path(cfg["messages"])
        self.store = store
        self.api = api or self._api
        self.fetch = fetch or self._fetch
        self.convert = convert
        self.lock = threading.Lock()       # the pairing code and the wrong-code count
        self.code, self.code_until, self.wrong = "", 0.0, []

    # -- Telegram
    def _api(self, method, net_timeout=15, **fields):
        data = urllib.parse.urlencode({k: v for k, v in fields.items() if v is not None}).encode()
        req = urllib.request.Request(f"https://api.telegram.org/bot{self.token}/{method}", data,
                                     {"Content-Type": "application/x-www-form-urlencoded"})
        with urllib.request.urlopen(req, timeout=net_timeout) as r:
            res = json.loads(r.read())
        if not res.get("ok"):
            raise RuntimeError(f"{method}: not ok")
        return res["result"]

    def _fetch(self, file_path):
        url = f"https://api.telegram.org/file/bot{self.token}/{urllib.parse.quote(file_path)}"
        with urllib.request.urlopen(url, timeout=30) as r:
            data = r.read(MAX_FILE + 1)
        if len(data) > MAX_FILE:
            raise ValueError("file too big")
        return data

    def say(self, chat, text, reply_to=None, wait=False):
        """A message on a thread of its own (the toy's request is never held up by Telegram)."""
        def send():
            try:
                self.api("sendMessage", chat_id=chat, text=text, reply_to_message_id=reply_to,
                         allow_sending_without_reply="true")
            except Exception as e:  # noqa: BLE001  (a missed note is not worth a crash)
                log(f"send failed: {type(e).__name__} {getattr(e, 'code', '')}")
        if wait or not self.background:
            return send()
        th = threading.Thread(target=send, daemon=True)
        th.start()
        return th

    # -- pairing
    def new_code(self):
        """For the parent page: a fresh code, valid PAIR_S (the old one stops working)."""
        with self.lock:
            self.code, self.code_until = f"{secrets.randbelow(10**6):06d}", time.time() + PAIR_S
            return self.code

    def code_shown(self):
        with self.lock:
            return (self.code, self.code_until) if self.code and time.time() < self.code_until else ("", 0)

    def _try_code(self, text):
        """True for the code on show (used up then). Only six digits count as a try: /start and chatter do not."""
        if not (len(text) == 6 and text.isascii() and text.isdigit()):
            return False
        now = time.time()
        with self.lock:
            if self.locked(now):
                return False
            if not self.code or now >= self.code_until:
                return False               # no code on show: nothing to guess, nothing counted (no lock-out by strangers)
            if secrets.compare_digest(text.encode(), self.code.encode()):
                self.code, self.code_until = "", 0
                return True
            self.wrong.append(now)
            return False

    def try_code(self, text):
        """The family page's pairing: the same one-time code as the bot's."""
        return self._try_code(text.strip())

    def locked(self, now=None):
        """Too many wrong codes this hour: no code is checked and strangers get no answer (self.lock held)."""
        now = now or time.time()
        self.wrong = [t for t in self.wrong if now - t < WRONG_WINDOW_S]
        return len(self.wrong) >= WRONG_MAX

    # -- updates
    def run(self):
        """The long poll, forever (a daemon thread). Off without a token."""
        if not self.token:
            return
        fails = 0
        while True:
            try:
                self.poll_once()
                fails = 0
            except Exception as e:  # noqa: BLE001  network gone, Telegram down: try again later
                fails += 1
                if fails > 1:              # (one dropped long poll is common: again at once)
                    log(f"poll failed: {type(e).__name__} {getattr(e, 'code', '')}")
                time.sleep(min(1 if fails == 1 else 5 * 2 ** (fails - 2), 300))

    def poll_once(self, timeout=50):
        with self.store.lock:
            offset = self.store.load().get("voice", {}).get("offset", 0)
        for u in self.api("getUpdates", net_timeout=timeout + 10, offset=offset, timeout=timeout,
                          allowed_updates='["message"]'):
            try:
                self.handle(u.get("message"))
            except Exception as e:  # noqa: BLE001  one bad update never stops the others
                log(f"update failed: {type(e).__name__}")
            with self.store.lock:          # done with it, even when it failed: never handled twice
                state = self.store.load()
                state.setdefault("voice", {})["offset"] = u["update_id"] + 1
                self.store.save(state)

    def handle(self, m):
        if not isinstance(m, dict) or (m.get("chat") or {}).get("type") != "private" or not m.get("from"):
            return                         # groups and channels: never
        uid, chat, mid = m["from"]["id"], m["chat"]["id"], m.get("message_id")
        with self.store.lock:
            parents = self.store.load().get("voice", {}).get("parents", [])
        if uid not in parents:
            text = (m.get("text") or "").strip()
            if text and self._try_code(text):
                with self.store.lock:
                    state = self.store.load()
                    v = state.setdefault("voice", {})
                    others = list(v.get("parents", []))
                    v["parents"] = others + [uid]
                    self.store.save(state)
                log("a phone paired")
                self.say(chat, T_PAIRED)
                for p in others:
                    self.say(p, T_NEW_PHONE)
            else:
                with self.lock:
                    quiet = self.locked()
                if not quiet:              # a flood of strangers gets silence, not a thread each
                    self.say(chat, T_ASK_CODE)
            return
        if (m.get("text") or "").strip() in ("/kod", "/code"):
            return self.say(chat, T_CODE.format(code=self.new_code()))
        v = m.get("voice")
        hearts = min(sum((m.get("text") or "").count(h) for h in ("❤", "♥", "💖", "💗", "💕")), 50)
        if hearts:                         # hearts as text: they fly to the toy too
            n = self.add_hearts(hearts, chat=chat)
            return self.say(chat, T_HEARTS_SENT.format(n=n))
        if not isinstance(v, dict) or not v.get("file_id"):
            return self.say(chat, T_VOICE_ONLY)
        if type(v.get("file_size")) is int and v["file_size"] > MAX_FILE:
            return self.say(chat, T_TOO_BIG)
        try:
            pack = self.convert(self._download(v["file_id"]))
        except Exception as e:  # noqa: BLE001
            log(f"voice failed: {type(e).__name__}")
            return self.say(chat, T_FAILED)
        self.keep(pack, chat, mid, m["from"].get("first_name"))

    def _download(self, file_id, tries=2):
        """getFile + the file; a dropped connection is tried once more (a blip cost a message once)."""
        for i in range(tries):
            try:
                return self.fetch(self.api("getFile", file_id=file_id)["file_path"])
            except OSError:                # URLError, RemoteDisconnected, timeouts: the network, not the file
                if i == tries - 1:
                    raise
                time.sleep(self.retry_pause)

    def keep(self, pack, chat, mid, by=None):
        """by: the sender's name, shown on the toy."""
        self.dir.mkdir(parents=True, exist_ok=True)
        with self.store.lock:
            state = self.store.load()
            v = state.setdefault("voice", {})
            taken = {m["id"] for m in kept(v, "msg")} | {v.get("toy_has"), v.get("toy_played"), *v.get("toy_msgs", [])}   # never "heard" before it is
            mid_new = next(i for i in iter(lambda: secrets.randbelow(MSG_ID_MAX) + 1, None) if i not in taken)
            f = self.dir / f"{mid_new}.bin"
            tmp = f.with_suffix(".tmp")
            tmp.write_bytes(pack)
            tmp.replace(f)
            by = str(by or "").encode()[:BY_BYTES].decode(errors="ignore")   # (never half a character)
            gone = push_kept(v, "msg", {"id": mid_new, "chat": chat, "reply_to": mid, "at": int(time.time()),
                                        "replied": False, "by": by}, KEEP_MSGS)
            plugged = state["toy"].get("plugged")
            self.store.save(state)
        for m in gone:
            (self.dir / f"{m['id']}.bin").unlink(missing_ok=True)
        log(f"message {mid_new}: {len(pack)} bytes")
        if chat is not None:               # (from the family page: it shows the state itself)
            self.say(chat, T_GOT + (T_BATTERY if plugged is False else ""), mid)
        return mid_new

    def add_hearts(self, n, chat=None):
        """n more hearts for the toy (a new id, so the toy takes the bigger count). -> how many wait now."""
        with self.store.lock:
            state = self.store.load()
            v = state.setdefault("voice", {})
            h = v.get("hearts") or {"n": 0, "chats": []}
            taken = {h.get("id"), v.get("toy_hearts")}
            h["id"] = next(i for i in iter(lambda: secrets.randbelow(0xFFFF) + 1, None) if i not in taken)
            h["n"] = min(h["n"] + n, HEARTS_MAX)
            if chat is not None and chat not in h["chats"]:
                h["chats"].append(chat)
            v["hearts"] = h
            self.store.save(state)
        log(f"hearts: {h['n']} waiting")
        return h["n"]

    # -- the toy
    def status(self, state, body):
        """Inside the store lock, with /v1/status's body: what the reply adds. Tells the sender once she heard it."""
        v = state.setdefault("voice", {})
        have = body.get("message")
        if type(have) is int and 0 <= have <= MSG_ID_MAX:
            v["toy_has"] = have
        extra = self._hearts(v, body)
        played = body.get("message_played")
        if type(played) is int:            # (not True, which == 1)
            v["toy_played"] = played
        toy = held(body, "messages")
        if toy is not None:
            v["toy_msgs"] = list(toy)
        msgs = kept(v, "msg")
        for msg in msgs:
            heard = (toy or {}).get(msg["id"], {}).get("played") is True or (type(played) is int and played == msg["id"])
            if heard and not msg.get("replied"):
                msg["replied"] = True
                if msg.get("chat") is not None:   # (a voice note from the family page has no chat)
                    self.say(msg["chat"], T_HEARD, msg.get("reply_to"))
        if toy is not None:                # oldest first: the toy puts each at the front of its list
            new = [{"id": m["id"], "by": m.get("by") or "", "played": bool(m.get("replied"))}
                   for m in reversed(msgs) if m["id"] not in toy]
            if new:
                extra["messages"] = new
        elif msgs and have != msgs[0]["id"]:   # older firmware: the newest one only
            extra["message"] = msgs[0]["id"]
        return extra

    def _hearts(self, v, body):
        have, seen = body.get("hearts"), body.get("hearts_seen")
        if type(have) is int:
            v["toy_hearts"] = have
        h = v.get("hearts")
        if h and type(seen) is int and seen == h["id"]:   # opened: forgotten (newer ones have a newer id)
            for c in h.get("chats", []):
                self.say(c, T_HEARTS_SEEN)
            v["hearts"] = h = None
            v["hearts_opened"] = int(time.time())
        return {"hearts": {"id": h["id"], "n": h["n"]}} if h and have != h["id"] else {}

    def message(self, state, mid):
        """GET /v1/message?id=: the pack, or None (gone: newer ones pushed it out)."""
        f = self.dir / f"{mid}.bin"
        return f.read_bytes() if any(m["id"] == mid for m in kept(state.get("voice", {}), "msg")) and f.is_file() else None
