# Toy ↔ home server (the "listener") — contract

The toy never talks to the internet for this. It talks to one machine on the home network (the
parent's MacBook) that turns her questions' spoken answers into text with Whisper, keeps the child's
"what made you happy today" answers in a private journal, and (test mode only) collects short audio
samples to learn what the TV sounds like. Nothing here is personal data in the repo: the server address,
the shared token and the child's name live in `~/.config/unicorn-pet/personal.json` on the Mac, and
the toy gets them in its private config file (`/unicorn/config.json` on the SD card or the internal
LittleFS partition, built by `tools/voice.py --personal`).

## Transport
- HTTP/1.1 on the LAN, default port **8765**, host from the config (`"listener": "my-mac.local:8765"`,
  resolved with mDNS). Plain HTTP is acceptable on the home LAN; every request carries
  `X-Token: <token>` from the config and the server answers 401 without it.
- The server drops a connection that sends nothing for 10 s and handles at most 16 at once (more are closed
  at once), so a half-sent request cannot tie it up.
- Audio: `Content-Type: audio/wav`, 16 kHz, mono, 16-bit PCM WAV (at most 10 s, ~320 KB).
- Every response is JSON. The toy waits at most **2 s** for /v1/ping and **6 s** for /v1/answer (and 6 s for
  the others), one deadline over the whole request: name lookup, connect, upload and the full reply; on
  timeout or any error it falls back to the on-screen ✔ / ✖ buttons (or, for the open question, to
  "voice heard → nice reply").

## Endpoints
| Method | Path | Request | Response |
|---|---|---|---|
| GET | `/v1/ping` | — | `{"ok": true, "server": "unicorn-listener", "version": 1}` |
| POST | `/v1/answer` | WAV body; headers `X-Question: TEETH_AM` (a key of tools/routines.py QUESTIONS, or `HAPPY`), `X-Kind: yesno` or `open`, `X-Recorded-At: 2026-11-13T19:05:00+01:00` (toy local time) | yesno: `{"answer": "yes"|"no"|"unclear"|"silent", "text": "<transcript>"}`; open: `{"answer": "said"|"silent", "text": "<transcript>"}` — an open answer is written to the journal |
| POST | `/v1/journal` | WAV body; headers `X-Question`, `X-Recorded-At` — an open answer recorded while the server was unreachable, uploaded later | `{"ok": true, "text": "<transcript>"}` |
| POST | `/v1/tv-sample` | WAV body (5 s); header `X-Recorded-At` — TV test mode only | `{"guess": "tv"|"not_tv", "confidence": 0.0-1.0}`; the server stores the sample with its guess for the parent to label |

## Classification (`/v1/answer`, yesno)
- `silent`: no speech (voice-activity check before Whisper, or an empty transcript).
- `yes` / `no`: Turkish keyword rules on the normalised transcript (evet, hı hı, tamam, fırçaladım,
  yedim, içtim, giydim, taradım, topladım, gittim … / hayır, yok, daha değil, fırçalamadım, yemedim …,
  negative suffixes -madım/-medim win over a plain verb), then English as a fallback.
- anything else: `unclear`.

## Journal (open answers)
`~/Documents/<name> günlüğü/YYYY-MM-DD.md` (the config's journal_dir; that is its default), one entry per
answer: time, the question asked, the transcript; the audio next to it as `YYYY-MM-DD_HHMMSS.wav`.

## TV test mode
What the toy does (core/game.cpp `check_tv`, `level_result`): by day only (never at bedtime, never with an
untrusted clock), once a minute it turns the microphone on for about a second and measures the ambient level on
the toy itself (nothing stored or sent). Only when two checks in a row find sustained sound (level at least
`TV_LEVEL_DB` in at least `TV_SUSTAIN_PCT` % of the frames: one slammed door does not count) does it record 5 s
and POST them to `/v1/tv-sample`: at most 6 samples an hour, and none within 10 minutes of the last while the same
sound goes on (unless its level changed by `TV_CHANGE_DB` or a quiet minute came between). On battery the toy
joins WiFi just for that sample; on USB power the link is up anyway. Test mode switches itself off 7 days after
it was switched on (`tv_test_since`).
Samples go to `~/Documents/unicorn-tv-samples/` (from the config) as `<timestamp>.wav` + `<timestamp>.json`
(`{"guess", "confidence", "label": null}`). A local page at `http://localhost:8765/tv` lists them with a
player, the guess, and two buttons (TV / normal) that set `label`; it shows the accuracy so far
(agreement of guess with label, and a confusion count). The toy does nothing else in test mode.

## Parent page and settings sync (added)
The listener also serves a **parent web page** on the LAN at `http://<mac>.local:8765/` (all pages
except the toy's /v1 endpoints need a parent login: a PIN/password from personal.json `"parent_pin"`,
session cookie, HttpOnly, SameSite=Strict; rate-limit wrong PINs). It is the comfortable place to set what the
toy's tiny settings screen also sets. Tabs, in Turkish (the parent's language), mobile-friendly:
- **Rutinler**: on/off; each question on/off; weekday wake, weekend wake, bedtime; holiday mode with
  optional date ranges; the weekly table (which question was asked, the answer yes/no/unclear/✔/✖, stars).
- **Günlük**: the "what made you happy" entries by date with transcript and an audio player; delete an entry.
- **TV**: test mode on/off; the labelling list (this is the /tv page) with accuracy and confusion.
- **Oyuncak**: language, volume, brightness, play limit, break length, calm mode, shake, the child's birthday; read-only: last
  seen, battery %, charging, firmware version, update available (the update itself stays on the toy).

Sync — the toy is the owner of its state, the page is a remote control:
| Method | Path | Request | Response |
|---|---|---|---|
| GET | `/v1/config` | `X-Token`; `X-Config-Rev: <rev the toy has>` | `{"rev": N, "settings": {...}}` or 304 when unchanged |
| POST | `/v1/status` | JSON `{"rev": N, "settings": {...}, "battery": 0-100|-1, "plugged": bool, "fw": N, "update": N|0, "day": {"answers": [{"q": "TEETH_AM", "a": "yes", "t": "07:12"}], "stars": 3}}` | `{"ok": true}` |
`settings` keys: `routines` (bool), `questions` ({key: bool}), `wake_weekday`, `wake_weekend`, `bedtime`
("HH:MM", any minute: the toy keeps the minute; its own screen steps by 10), `holiday` (bool), `holiday_ranges` ([["YYYY-MM-DD","YYYY-MM-DD"]]), `tv_test` (bool), `tv_test_since`
("YYYY-MM-DD", or ""; the page sets it to today when it turns test mode on; the toy keeps that date, however late
the config reaches it, and ends test mode 7 days after it, at once if those are already over), `lang`
(tr|en|…), `volume` (0 normal,1 low,2 off), `brightness` (1-255), `play_min`, `break_min`, `calm`, `shake` (bool), `kid_bday` (the child's birthday, `YYYY-MM-DD` or `""` for none: a party on the toy that day; the toy reports it back but never changes it), `zone` (where the toy lives, for its clock: a name from `ZONES` in server/parent.py, `""` = automatic; the toy ignores it here and never reports it: it takes it from the `"zone"` that every `/v1/status` reply carries, absent = no change).
Every change on either side bumps `rev`; the toy applies a newer page config when it connects and posts
its full state after any connection, so a change made on the toy's own screen shows up on the page next time.
On a conflict (both changed since the last sync) the toy's own change wins for that key (the person holding
the toy is right there). The toy marks a key as "changed here" until a status carrying that change is acknowledged
(200); a key changed again while that request was out stays marked for the next status. The toy connects at its usual moments only (answers, clock sync, TV samples), so a
page change reaches it within hours; the page says "will reach the toy next time it connects (last seen …)".

Server details (as built, server/parent.py): unknown keys and invalid values in a toy's `settings` are dropped
(the page refuses them; a date must be a real calendar day); `questions` may be partial (missing keys stay on).
A status of the wrong shape (not an object, a bad `rev`, `day.answers` not a list) gets 400. The conflict rule is a three-way
merge against what the toy started from: the settings GET /v1/config handed out at the `rev` it reports (kept from
the GET until the toy acknowledges that rev), or, when it has not fetched since, the settings it reported last
time. A key whose value differs from that is the toy's change and wins (so a status that arrives after a newer page
change only acknowledges the older one); `rev` is a uint32 (400 otherwise, and the server's own count wraps); every other key keeps the page's value. `questions` is merged the same way per question,
so the toy switching one off does not undo the page switching another. After the merge `rev` becomes the toy's rev
when the toy already has exactly the merged settings (so its next GET is a 304), otherwise one more than
both. A missing or non-numeric `X-Config-Rev` always gets the full config. `day` is stored under the Mac's
date when it arrives. The parent page opens without the PIN only in a browser on the Mac itself
(`http://localhost:8765/`, which is also where `/tv` lives).

## The parents' voice messages (added)
The reverse of the toy box's love button: a parent sends a Telegram voice message, the toy plays it to the
child. A second bot of the parents' own (personal.json `"voice_bot": {"token": …}`; never in the repo), read by
the listener with `getUpdates` (server/voicebot.py; private chats only, the update offset kept in state.json).
- **Pairing**: the Oyuncak tab's "Telefon eşleştir" shows a one-time code, valid 10 minutes; the parent sends it to
  the bot and that Telegram user may send messages from then on. Already paired phones are told when a new one
  pairs. At most 20 wrong codes an hour from anyone, then no code is checked. The parent PIN never goes to Telegram.
- **A message**: a voice note of at most 1 MB is fetched, cut at 30 s (the sender's `duration` is not trusted),
  loudness evened out, and encoded as a one-clip UPO1 pack (tools/voice.py's Opus settings, ≤ 96 KB). It gets a
  random id 1..32767, different from the last one and from what the toy reported; a newer message replaces it.

| Method | Path | Request | Response |
|---|---|---|---|
| POST | `/v1/status` | adds `"message": <id of the message whose audio the toy holds, 0 none>`, `"message_played": <id>` once the child played it | adds `"message": <id>` while the listener's message differs from the toy's |
| GET | `/v1/message?id=<id>` | `X-Token` | the pack (binary), 404 once a newer message replaced it |

The toy keeps the audio in RAM only (Save::msg_id keeps the id, bit 15 = played): after a restart it reports 0 and
fetches the same message again, which neither knocks nor un-plays it. It shows an envelope on the home screen (not
asleep, not at a party); a tap plays it, as often as she likes. The first `message_played` for a message makes the
bot answer "Dinlendi ✓" under the parent's voice note (once). On battery the toy also joins now and then for one
sync (core Game::check_poll): once each time the screen lights, never in the dark or at bedtime; a try that cannot
sync (away from home) skips the lightings of the next 5 min, then 10, then 20. The bot tells the sender when the toy last reported
battery power. Nothing the bot says carries
the child's name.

### Hearts (added)
A heart emoji to the bot (up to 50 in one message), the parent page's "❤️ Kalp gönder" or the family page adds to
the hearts waiting (at most 999), each time under a new random id. The toy shows a pink letter with the count; a
tap opens it and that many hearts (60 at most) rise over the screen.

| Method | Path | Request | Response |
|---|---|---|---|
| POST | `/v1/status` | adds `"hearts": <id the toy holds, 0 none>`, `"hearts_seen": <id>` once opened | adds `"hearts": {"id", "n"}` while the waiting ones differ from the toy's |

`hearts_seen` equal to the waiting id clears them; the bot tells the Telegram senders "Kalpleriniz açıldı".

### The parents' photo (added)
| Method | Path | Request | Response |
|---|---|---|---|
| POST | `/v1/status` | adds `"photo": <id the toy holds, 0 none>`, `"photo_seen": <id>` once opened | adds `"photo": <id>` while the listener's photo differs |
| GET | `/v1/photo?id=<id>` | `X-Token` | 368×448 RGB565 little-endian, 329,728 bytes (binary); 404 once replaced |

The toy keeps it in PSRAM only (two buffers: the one on show is never written) and shows a picture frame on the
home screen; a tap fills the screen with it until a tap, a button or 30 s.

### The parents' own routines (added)

Up to 8 yes/no questions in the parents' words (family page ⚙️ "Kendi rutinlerimiz"), the toy's `Q_C1..Q_C8`.
`GET /api/routines` lists the slots; `POST /api/routines` `{"slot": 0..7, "routine": {"text", "when": "am"|"pm"|"at",
"at": "HH:MM", "days": "all"|"school"|"free"}}` saves one (`"routine": null` deletes it). Text: 3–80 characters,
control characters and `[]<>{}` dropped, a `?` added if it ends without punctuation. Saved at once; a worker thread
on the Mac then says it in her voice (`tools/voice.py`, ElevenLabs, cached; the key from the environment or
`~/.config/unicorn-pet/elevenlabs.key`) and writes `custom.bin` next to `state.json`. A routine whose voice could
not be made is left out of the file and shown "ses bekliyor"; it is tried again at the next save or listener start.
New wording is a new routine on the toy (`sver` changes: today's ask and answer start afresh); a new time is not.

The toy reports `"custom": <version it holds>` in `/v1/status` (0 = none; the key's presence says it takes one).
The reply carries `"routines": <version>` when the Mac has a newer one, and the toy fetches
`GET /v1/routines?ver=N` (`application/x-unicorn-custom`, 404 if not that version), checks it
(`core custom_pack`: every clip of every slot it uses), keeps it in LittleFS (`/custom.bin`, temporary file, read
back, renamed) and applies its table. Format: `"UCR1"`, u16 ver, u16 8, 8 × (u8 when, u8 days, u16 at, u16 sver,
u16 0), then a UPO1 pack of 100 clips (0–9 yes, 10–19 no, 20 + 10·slot: its asks). A yes gives hearts, not a
star. Answers come to `/v1/answer` with `X-Question: C1`..`C8` (yesno only) and in the day's answers.

### Hearts on the photo, and notifications (added)

While the parents' photo is open on the toy, each tap on it is a heart (`Game::photo_hearts`, RAM, per photo;
the tap that opened it does not count; buttons close it, 30 s after the last tap it closes by itself). The
toy reports `"photo_hearts": n` with `"photo"` in `/v1/status`, settled like the love presses (20 s after the
last tap, one status). The Mac keeps the photo's running total (a count that went down is a restart: all new)
and sends **the photo's sender** a Web Push: "Fotoğrafınıza N kalp geldi ❤️", one notification per photo
(`tag`/`Topic` photo-<id>: a later burst replaces it). `/api/state` shows `photo_hearts`.

Web Push (`server/push.py`, the `cryptography` package in the listener's venv): VAPID ES256 (key made once in
`~/.config/unicorn-pet/vapid.pem`, 600; its public half is `/api/state` `push_key`), RFC 8291 aes128gcm (checked
against the RFC's test vector). The page's "🔔 Kalp gelince bana haber ver" registers `sw.js` (notifications only,
no fetch handler) and `POST /api/push {"subscription": PushSubscription.toJSON()}` (null stops); it re-sends the
subscription on every visit once allowed. Only https endpoints of FCM, Apple, Mozilla and Windows push services
are accepted and contacted, without following redirects; a 404/410 forgets the subscription. iPhone: web push only
in the page added to the Home Screen, which has its own cookies (pair again there).

### The toy's WiFi networks from the family page (added)
- `/v1/status` carries `"wifi": {"nets": [{"ssid": "...", "fixed": true?}], "on": "<the network she is on>",
  "seq": n}`: the networks she knows (names only; `fixed` = built in through secrets.h) and the last change from
  the page she has applied (RAM only: 0 after a boot). A toy that never sends it gets no changes.
- The reply carries `"wifi": [{"seq": n, "add": ssid, "pass": p} | {"seq": n, "del": ssid}]`, every change she has
  not reported yet, in order (at most 6). She applies them on her main task (add = add or replace, newest first;
  forgetting an absent one is nothing), then reports the highest seq. A change waits on the Mac (`server/wifi.py`)
  until then, and a week at most; the password is gone from the Mac once she has it.
- Refused on both ends: the network she is on right now (forgetting it or a new password, a typo, would strand her
  away from the listener; only she can fix that), a built-in one, more than 5 saved. Not joined from here: the page
  says "henüz denenmedi" until she reports being on it.
- Family page: `GET /api/wifi` → `{known, nets: [{ssid, fixed, untested}], on, seen, pending: [{op, ssid}], max}`
  (never a password); `POST /api/wifi` `{"add": ssid, "pass": p}` | `{"del": ssid}` | `{"cancel": ssid}` (take
  back what still waits).

## The family page (added)
Voice, hearts and a photo from any phone. Two halves, so this Mac is never opened to the web:
- **The front** (server/family_front.py, standard library only) runs on the home server with the Cloudflare
  Tunnel's connector (server/tunnel.py creates the tunnel, route and DNS; server/deploy-family.sh installs both
  as systemd user services). It serves the page, checks the cookie, Origin, rate limits and body sizes.
- **The Mac side** (server/family.py): the listener's `/family/*`, called by the front over the home network
  with a shared key (personal.json `"family": {"host", "key"}`; off without a key: 404, as if not there).

Pairing: the same one-time code as the bot's (the parent page, or `/kod` to the bot). The phone gets a random
256-bit token in a `__Host-dev` cookie (Secure, HttpOnly, SameSite=Lax, a year; POSTs are held to Origin); state.json keeps its SHA-256
and the name given. The bot's phones are told; the parent page lists and removes them. Every request but the page
and `/api/pair` needs the cookie, and the Mac must know it before a body is read; every POST needs
`Origin: https://<host>`; 60 actions per phone (and pairing tries per address) per 10 minutes; CSP `'self'`.
503 `{"error": "mac"}`: the Mac is asleep or away. A Cloudflare firewall rule may keep the page to some countries;
outside them a request with the cookie still passes (the front checks it), pairing never does.

| Method | Path (front) | Request | Response |
|---|---|---|---|
| GET | `/`, `/app.js`, `/app.css`, `/icon.svg` | — | the page |
| GET | `/api/state` | cookie | `label`, `message` (bekliyor/dinlendi), `hearts`, `hearts_opened`, `photo`, `toy` |
| POST | `/api/pair` | `{"code", "label"}` | `{"ok"}` and the cookie; 401 wrong or spent code |
| POST | `/api/heart` | `{"n": 1..50}` | `{"ok", "hearts": <waiting>}` |
| POST | `/api/voice` | the page's own recording (audio/webm, audio/mp4, audio/ogg; ≤ 2 MB) | `{"ok", "id"}`; 422 unreadable |
| POST | `/api/photo` | `image/jpeg` ≤ 1 MB, ≤ 2 MP (the page crops it to 368×448 first) | `{"ok", "id"}`; 422 unreadable |
| POST | `/api/forget` | — | this phone unpaired |
| GET | `/api/settings` | cookie | the parent page's Oyuncak and Rutinler settings, `pending` (not yet on the toy), labels |
| POST | `/api/settings` | a patch of those keys | saved as from the parent page (same checks; 400 on a bad value) |

Any paired phone may change the settings (the parents' choice). The journal (her recorded answers) and the TV
test stay on the home page only.

The Mac side's routes are family.py's docstring: the same actions with `X-Family-Key`, and the phone's token in
`X-Family-Device`.
