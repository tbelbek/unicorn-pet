"""The parents' own routines (the family page's ⚙️): a yes/no question in their words, said in the unicorn's
voice, at a time they pick. Up to routines.CUSTOM_SLOTS of them, the toy's Q_C1.. (core/routine.gen.h).

The page saves a routine at once (state.json "custom"); a worker thread then makes its clips (tools/voice.py,
ElevenLabs, cached) and writes custom.bin next to state.json, the format core/unicorn.h custom_pack() reads:
"UCR1", u16 ver, u16 slots, slots x (u8 when, u8 days, u16 at, u16 ver, u16 0), then a UPO1 pack of C_CLIPS.
A routine whose voice could not be made (no key, the month's characters spent) stays out of the file and the
page shows it waiting; it is tried again with the next save. The toy reports "custom" (the version it holds)
in /v1/status, which also says it takes one: the reply offers "routines" when the Mac has a newer one.
"""
import os
import re
import struct
import sys
import threading
import unicodedata
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import routines  # noqa: E402

SLOTS = routines.CUSTOM_SLOTS
KEYS = [f"C{i + 1}" for i in range(SLOTS)]           # X-Question / day answers
WHEN = {"am": 1, "pm": 2, "at": 4}                     # core QW_AM, QW_PM, QW_AT, + 1
DAYS = {"all": 0, "school": 1, "free": 2}              # core QD_ALL, QD_SCHOOL, QD_FREE
TEXT_MIN, TEXT_MAX = 3, 80
C_YES, C_NO, C_ASK, VARIANTS = 0, 10, 20, 10           # routine.gen.h
C_CLIPS = C_ASK + VARIANTS * SLOTS
HEAD = 8 + SLOTS * 8


def clean(text):
    """The parents' words as she will say them: one line, no control characters, a question mark at the end."""
    if not isinstance(text, str):
        raise ValueError("metin")
    t = "".join(" " if unicodedata.category(c)[0] == "C" else c for c in unicodedata.normalize("NFC", text))
    t = re.sub(r"\s+", " ", re.sub(r"[\[\]<>{}]", "", t)).strip()   # [..]: a delivery tag to the voice, not words
    if not TEXT_MIN <= len(t) <= TEXT_MAX:
        raise ValueError(f"metin {TEXT_MIN}-{TEXT_MAX} karakter olmalı")
    if t[-1] not in "?!.":
        t += "?"
    return t


def _slots(state):
    c = state.setdefault("custom", {"ver": 0, "built": 0, "slots": [None] * SLOTS})
    c["slots"] = (c.get("slots") or [])[:SLOTS] + [None] * (SLOTS - len(c.get("slots") or []))
    return c


def _next(v):
    return v % 0xFFFF + 1                              # 1..65535: the toy's u16, never 0 (none)


def change(state, slot, entry):
    """The page saved slot (0..SLOTS-1): entry {"text", "when", "at" "HH:MM", "days"}, or None to delete it.
    ValueError for anything the toy could not take. True if it changed (a new version to build)."""
    if type(slot) is not int or not 0 <= slot < SLOTS:
        raise ValueError("slot")
    c = _slots(state)
    old = c["slots"][slot]
    if entry is None:
        new = None
    else:
        if not isinstance(entry, dict):
            raise ValueError("rutin")
        when, days = entry.get("when"), entry.get("days", "all")
        if when not in WHEN or days not in DAYS:
            raise ValueError("ne zaman")
        at = entry.get("at", "") if when == "at" else ""
        if when == "at" and not (isinstance(at, str) and re.fullmatch(r"([01]\d|2[0-3]):[0-5]\d", at)):
            raise ValueError("saat")
        new = {"text": clean(entry.get("text")), "when": when, "at": at, "days": days}
        if old and old["text"] == new["text"]:
            new["sver"] = old["sver"]                  # the same words: today's answer stands
        if old and all(old.get(k) == new.get(k) for k in ("text", "when", "at", "days")):
            return False
    if old is None and new is None:
        return False
    c["ver"] = _next(c.get("ver", 0))
    if new is not None and "sver" not in new:
        new["sver"] = c["ver"]                         # new words: a new routine for the toy (it starts afresh)
    c["slots"][slot] = new
    return True


def view(state, busy=False):
    """For the page: the slots (None = free), each with ready (her voice is made) or waiting."""
    c = _slots(state)
    ready = set(c.get("ready", []))
    out = []
    for i, s in enumerate(c["slots"]):
        out.append(None if s is None else {"slot": i, "text": s["text"], "when": s["when"], "at": s["at"],
                                           "days": s["days"], "ready": f"{i}:{s['sver']}" in ready})
    return {"routines": out, "busy": busy or c.get("built") != c.get("ver"), "max": SLOTS, "text_max": TEXT_MAX}


def status(state, report):
    """Inside /v1/status (store lock held): offer the newest custom.bin to a toy that takes one."""
    have = report.get("custom") if isinstance(report, dict) else None
    built = (state.get("custom") or {}).get("built", 0)
    return {"routines": built} if type(have) is int and built and have != built else {}


def pack_bytes(ver, table, shared, asks):
    """table: SLOTS x (when, days, at, sver) or None; shared: 20 Ogg clips (yes, no); asks: slot -> 3 Ogg clips."""
    import voice
    clips, index = list(shared), []
    for i in range(C_CLIPS):
        if i < C_ASK:
            index.append(i)
        else:
            k, v = divmod(i - C_ASK, VARIANTS)
            if k in asks:
                if v < len(asks[k]):
                    clips.append(asks[k][v])
                index.append(len(shared) + sum(len(asks[j]) for j in asks if j < k) + v % len(asks[k]))
            else:
                index.append(0)                         # an empty slot: never said (its table entry is 0)
    upo = voice.pack(clips, len(clips))                 # the clips once, then the table points into them
    n = len(clips)
    offs = [struct.unpack_from("<II", upo, 8 + 8 * j) for j in range(n)]
    body_at = 8 + 8 * n
    base = 8 + 8 * C_CLIPS
    tab = b"".join(struct.pack("<II", offs[j][0] - body_at + base, offs[j][1]) for j in index)
    pack = b"UPO1" + struct.pack("<HH", C_CLIPS, C_CLIPS) + tab + upo[body_at:]
    head = b"UCR1" + struct.pack("<HH", ver, SLOTS)
    for t in table:
        head += struct.pack("<BBHHH", *(t or (0, 0, 0, 0)), 0)
    return head + pack


KEY_FILE = Path.home() / ".config/unicorn-pet/elevenlabs.key"   # (mode 600) for launchd, which has no shell env


def load_key():
    """The voice's API key: the environment's, else KEY_FILE's. Never logged."""
    if not os.environ.get("ELEVENLABS_API_KEY") and KEY_FILE.exists():
        os.environ["ELEVENLABS_API_KEY"] = KEY_FILE.read_text().strip()


def _speak(text):
    import voice
    return voice.clip(text, "tr", None)


class Builder:
    """Makes custom.bin after a save, one build at a time, until it matches the newest version."""

    def __init__(self, store, path, name="", speak=_speak):
        self.store, self.path, self.name, self.speak = store, Path(path), name, speak
        self.lock = threading.Lock()
        self.running = False
        self.background = True                          # (tests: in line)
        self.shared = None
        self.asks = {}                                  # (text) -> 3 clips, made once per wording

    def busy(self):
        return self.running

    def retry(self):
        """At start: routines still waiting for their voice (no key or no quota last time) get another try."""
        with self.store.lock:
            st = self.store.load()
            c = _slots(st)
            ready = set(c.get("ready", []))
            if any(s and f"{i}:{s['sver']}" not in ready for i, s in enumerate(c["slots"])):
                c["ver"] = _next(c.get("ver", 0))
                self.store.save(st)
        self.kick()

    def kick(self):
        with self.lock:
            if self.running:
                return
            self.running = True
        if self.background:
            threading.Thread(target=self._loop, daemon=True).start()
        else:
            self._loop()

    def _loop(self):
        done = False
        try:
            while True:
                with self.store.lock:      # a save takes this lock first, then kicks: none slips between
                    c = _slots(self.store.load())
                    ver, slots = c.get("ver", 0), [dict(s) if s else None for s in c["slots"]]
                    if c.get("built") == ver:
                        with self.lock:
                            self.running, done = False, True
                        return
                ready = self._build(ver, slots)
                with self.store.lock:
                    st = self.store.load()
                    c = _slots(st)
                    c["built"], c["ready"] = ver, ready
                    self.store.save(st)
        finally:
            if not done:                   # (an error: the next save tries again)
                with self.lock:
                    self.running = False

    def _say(self, text):
        try:
            return self.speak(text)
        except (Exception, SystemExit) as e:  # noqa: BLE001  no key, no quota, no network: this one waits
            print(f"custom: voice failed: {type(e).__name__}", flush=True)
            return None

    def _build(self, ver, slots):
        if self.shared is None:
            shared = [self._say(t) for t in routines.CUSTOM_YES + routines.CUSTOM_NO]
            self.shared = shared if all(shared) else None
        table, asks, ready = [None] * SLOTS, {}, []
        for k, s in enumerate(slots):
            if not s or self.shared is None:
                continue
            if s["text"] not in self.asks:
                said = [self._say(f.format(name=self.name, q=s["text"]) if self.name else s["text"])
                        for f in (routines.CUSTOM_ASK if self.name else routines.CUSTOM_ASK[1:2])]
                if not all(said):
                    continue
                self.asks[s["text"]] = said
            asks[k] = self.asks[s["text"]]
            h, m = (int(x) for x in s["at"].split(":")) if s["at"] else (0, 0)
            table[k] = (WHEN[s["when"]], DAYS[s["days"]], h * 60 + m, s["sver"])
            ready.append(f"{k}:{s['sver']}")
        data = pack_bytes(ver, table, self.shared or [_silence()] * C_ASK, asks)
        tmp = self.path.with_suffix(".tmp")
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.replace(tmp, self.path)
        return ready

    def file(self, ver):
        """GET /v1/routines?ver=: the file, if it is that version."""
        try:
            data = self.path.read_bytes()
        except OSError:
            return None
        return data if len(data) > HEAD and struct.unpack_from("<H", data, 4)[0] == ver else None


def _silence():
    """A tiny valid clip for a pack without her yes and no yet (every slot is empty then, so it is never said)."""
    import voice
    return voice.ffmpeg(["-f", "lavfi", "-i", "anullsrc=r=16000:cl=mono", "-t", "0.2", *voice.OPUS, "pipe:1"], b"")
