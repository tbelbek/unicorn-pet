"""Pure-Python checks for server/listener.py (no Whisper model, no numpy needed): `make -C test listener`."""
import array
import io
import json
import math
import os
import random
import re
import socket
import stat
import struct
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
import wave
from http.server import ThreadingHTTPServer
from pathlib import Path

import http.client

import listener as L
import parent as P
import voicebot as VB
import family as F
import family_front as FF
import custom as C
import push as W
import wifi as WF
import voice as V

YES = ["evet", "Evet.", "Evet fırçaladım", "EVET!", "eveeet", "Evet, fırçaladım.", "hı hı", "Hı hı.", "Hıhı",
       "hı-hı", "Tamam", "tamamdır", "he", "Heee", "aynen", "Tabii ki", "elbette", "Fırçaladım", "fırçaladık",
       "Yedim", "kahvaltımı yaptım", "kahvaltı ettim", "İçtim", "vitaminimi içtim", "Giydim", "giyindim",
       "okul kıyafetlerimi giydim", "Taradım", "saçlarımı taradım", "Topladım", "oyuncaklarımı topladım",
       "Gittim", "tuvalete gittim", "vitaminimi aldım", "bitti", "bitirdim", "Unutmadım", "hayır unutmadım",
       "Evet anne", "üstümü değiştirdim", "pijamalarımı çıkardım", "yerlerine koydum", "tuvalete uğradım",
       "sildim", "yes", "Yeah", "okay", "okey", "Mhm", "Evet. Altyazı M.K."]
NO = ["hayır", "Hayır.", "HAYIR", "hayııır", "Yok", "yok fırçalamadım", "Yok, fırçalamadım.", "yoo", "Daha değil",
      "henüz değil", "Fırçalamadım", "yemedim", "İçmedim", "giymedim", "giyinmedim", "taramadım", "toplamadım",
      "gitmedim", "Unuttum", "unuttum ya", "evet ama yemedim", "fırçaladım yok fırçalamadım", "olmadı",
      "Değil", "yapmadım", "yapamadım", "istemiyorum", "şimdi fırçalayacağım", "birazdan gideceğim",
      "yapmadık", "cık", "no", "Nope", "not yet", "Hı hı, ama yemedim.", "hı hı yok"]
UNCLEAR = ["bilmiyorum", "Bilmiyorum.", "bilmem", "Hatırlamıyorum", "emin değilim", "belki", "anlamadım", "Ne?",
           "efendim", "kırmızı balon", "hmm", "Pamuk nerede", "annem", "dişler", "", "Altyazı M.K.", "adım Pamuk",
           "galiba fırçaladım", "bilmiyorum yemedim galiba"]


def wav_bytes(samples, rate=16000, ch=1, width=2):
    b = io.BytesIO()
    with wave.open(b, "wb") as w:
        w.setnchannels(ch), w.setsampwidth(width), w.setframerate(rate)
        w.writeframes(array.array("h", samples).tobytes() if width == 2 else bytes(len(samples) * width))
    return b.getvalue()


def tone(seconds, db, start=0.0, total=None, noise_db=None):
    """A 300 Hz tone of `seconds` at `db` dBFS starting at `start` inside `total` s, over optional noise."""
    total = total or seconds
    rnd = random.Random(1)
    amp, namp = 32767 * 10 ** (db / 20) * math.sqrt(2), (32767 * 10 ** (noise_db / 20) if noise_db else 0)
    out = []
    for i in range(int(total * 16000)):
        t = i / 16000
        v = amp * math.sin(2 * math.pi * 300 * t) if start <= t < start + seconds else 0
        out.append(max(-32768, min(32767, int(v + rnd.gauss(0, namp)))))
    return out


class Classify(unittest.TestCase):
    def check(self, phrases, want):
        bad = [(p, L.classify_yesno(L.clean_transcript(p))) for p in phrases
               if L.classify_yesno(L.clean_transcript(p)) != want]
        self.assertEqual(bad, [], f"should be {want}")

    def test_yes(self):
        self.check(YES, "yes")

    def test_no(self):
        self.check(NO, "no")

    def test_unclear(self):
        self.check(UNCLEAR, "unclear")

    def test_fold(self):
        self.assertEqual(L.fold("IŞIK İçtim, Hayııır!"), ["isik", "ictim", "hayir"])


class Transcript(unittest.TestCase):
    def test_hallucinations_dropped(self):
        for t in ["Altyazı M.K.", "[Müzik]", "(Müzik)", "İzlediğiniz için teşekkür ederim.", "♪♪", "...",
                  "Abone olmayı unutmayın!", "Thanks for watching!", " ", "*alkış*", "Müzik.", "MÜZİK"]:
            self.assertEqual(L.clean_transcript(t), "", t)

    def test_real_text_kept(self):
        self.assertEqual(L.clean_transcript("Evet fırçaladım. Altyazı M.K."), "Evet fırçaladım.")
        self.assertEqual(L.clean_transcript("Bugün parkta salıncağa bindim."), "Bugün parkta salıncağa bindim.")
        self.assertEqual(L.clean_transcript("Müzik dinledim."), "Müzik dinledim.")  # music, said by the child
        self.assertEqual(L.clean_transcript("Müzik. Dans ettim."), "Dans ettim.")

    def test_same_name_never_shared(self):
        with tempfile.TemporaryDirectory() as d:
            cfg = {"journal": Path(d), "name": "Test"}
            when = L.datetime(2026, 11, 13, 19, 5, 7)
            ts = [threading.Thread(target=L.write_journal, args=(cfg, "HAPPY", when, f"cevap {i}", b"W%d" % i))
                  for i in range(8)]
            [t.start() for t in ts]
            [t.join() for t in ts]
            wavs = sorted(Path(d).glob("*.wav"))
            self.assertEqual(len(wavs), 8)
            self.assertEqual(sorted(w.read_bytes() for w in wavs), sorted(b"W%d" % i for i in range(8)))
            items = P.journal_entries(d)[0][1]
            self.assertEqual(sorted(i[3] for i in items), [w.name for w in wavs], "each entry its own recording")

    def test_delete_and_append_share_one_lock(self):
        with tempfile.TemporaryDirectory() as d:
            cfg = {"journal": Path(d), "name": "Test"}
            L.write_journal(cfg, "HAPPY", L.datetime(2026, 11, 13, 19, 5, 7), "bir", b"x")
            with P.JOURNAL_LOCK:
                dl = threading.Thread(target=P.journal_delete, args=(d, "2026-11-13_190507.wav"))
                ap = threading.Thread(target=L.write_journal,
                                      args=(cfg, "HAPPY", L.datetime(2026, 11, 13, 19, 6, 0), "iki", b"y"))
                dl.start(), ap.start()
                time.sleep(0.2)
                self.assertTrue(dl.is_alive() and ap.is_alive(), "both wait for the journal lock")
            dl.join(), ap.join()
            self.assertEqual([i[2] for i in P.journal_entries(d)[0][1]], ["iki"])


class Audio(unittest.TestCase):
    def test_wav_validation(self):
        self.assertEqual(len(L.read_wav(wav_bytes([0] * 16000))), 16000)
        for bad in [wav_bytes([0] * 100, rate=44100), wav_bytes([0] * 100, ch=2), wav_bytes([0] * 100, width=1),
                    wav_bytes([0] * 16000 * 11), b"RIFF....nope", b"",
                    b"RIFF" + struct.pack("<I", 36) + b"WAVEJUNK" + struct.pack("<I", 100) + b"\0" * 24]:
            with self.assertRaises(ValueError):
                L.read_wav(bad)

    def test_voice_activity(self):
        self.assertFalse(L.has_voice(array.array("h", [0] * 80000)), "digital silence")
        self.assertFalse(L.has_voice(array.array("h", tone(0, -60, total=5, noise_db=-55))), "room hiss")
        self.assertFalse(L.has_voice(array.array("h", tone(0.1, -20, 1, 5, noise_db=-60))), "a click")
        self.assertTrue(L.has_voice(array.array("h", tone(0.6, -25, 1, 5, noise_db=-60))), "a short 'evet'")
        self.assertTrue(L.has_voice(array.array("h", tone(5, -25, total=5))), "talking the whole clip")
        self.assertTrue(L.has_voice(array.array("h", tone(0.8, -30, 1, 5, noise_db=-45))), "over a fan")
        self.assertTrue(L.has_voice(array.array("h", tone(0.15, -40, 1, 5, noise_db=-55))), "a quiet 'hı hı' far away")
        self.assertFalse(L.has_voice(array.array("h", tone(0, -60, total=5, noise_db=-47))), "a loud fan, nobody")


class Sync(unittest.TestCase):
    def toy(self, state, rev, **changes):
        settings = {**state["toy_settings"], **changes}
        return P.toy_report(state, {"rev": rev, "settings": settings}, today="2026-11-13")

    def test_first_contact_toy_wins(self):
        s = P.new_state()
        self.toy(s, 0, bedtime="20:00", volume=1)
        self.assertEqual((s["settings"]["bedtime"], s["settings"]["volume"], s["rev"]), ("20:00", 1, 0))
        self.assertIsNone(P.config_for(s, 0), "the toy has it all: 304")

    def test_page_change_reaches_toy_and_survives_a_stale_report(self):
        s = P.new_state()
        self.assertTrue(P.page_change(s, {"bedtime": "20:30"}))
        self.assertFalse(P.page_change(s, {"bedtime": "20:30"}), "no change, no new rev")
        self.assertEqual(s["rev"], 1)
        self.assertEqual(P.config_for(s, 0), {"rev": 1, "settings": s["settings"]})
        self.toy(s, 0)  # posted before it fetched the config: the page's change must not be undone
        self.assertEqual(s["settings"]["bedtime"], "20:30")
        self.assertEqual(s["rev"], 2, "newer than both, so the toy fetches it")
        self.toy(s, 2, bedtime="20:30")  # applied it
        self.assertEqual(s["rev"], 2)
        self.assertIsNone(P.config_for(s, 2))

    def test_kid_birthday_set_on_the_page_only(self):
        s = P.new_state()  # (a made-up date: the real one is only ever typed on the parent page)
        for bad in ("2021-02-29", "19-06-2019", "2019-6-19", 20190619):
            with self.assertRaises(ValueError):
                P.page_change(s, {"kid_bday": bad})
        self.assertTrue(P.page_change(s, {"kid_bday": "2019-06-19"}))
        got = P.config_for(s, 0)
        self.assertEqual(got["settings"]["kid_bday"], "2019-06-19")
        self.toy(s, got["rev"], kid_bday="2019-06-19")  # the toy reports it back unchanged: settled
        self.assertIsNone(P.config_for(s, got["rev"]), "no new rev for an echo")
        patch = P.form_patch({"_tab": ["oyuncak"], "lang": ["tr"], "volume": ["0"], "brightness": ["180"],
                              "play_min": ["10"], "break_min": ["30"], "kid_bday": [""]}, s)
        self.assertEqual(patch["kid_bday"], "", "an empty field clears it (sent, not left out)")
        self.assertTrue(P.page_change(s, patch))
        self.assertEqual(P.config_for(s, got["rev"])["settings"]["kid_bday"], "")

    def test_zone_from_the_page(self):
        rules = (Path(__file__).resolve().parent.parent / "fw/src/tz.h").read_text().split("ZONES[] = {")[1].split("};")[0]
        self.assertEqual(set(re.findall(r'\{"([^"]+)",', rules)), set(P.ZONES), "the page offers what the toy knows")
        with tempfile.TemporaryDirectory() as d:
            store = P.Store(Path(d) / "state.json")
            old = P.new_state()
            del old["settings"]["zone"], old["toy_settings"]["zone"]
            store.save(old)
            s = store.load()               # a file from before the setting
        self.assertEqual(s["settings"]["zone"], "")
        for bad in ("Asia/Nowhere", None, 3, []):
            with self.assertRaises(ValueError):
                P.page_change(s, {"zone": bad})
        self.assertTrue(P.page_change(s, {"zone": "Europe/Istanbul"}))
        self.assertIn('value="Europe/Istanbul" selected', P.tab_oyuncak(s))
        rev = P.config_for(s, 0)["rev"]
        toy = {k: v for k, v in s["settings"].items() if k != "zone"}
        for _ in range(2):                 # the toy never reports it: kept, and no endless new revs
            P.toy_report(s, {"rev": rev, "settings": toy})
            self.assertEqual((s["settings"]["zone"], s["rev"]), ("Europe/Istanbul", rev))

    def test_settings_the_toy_tells_first(self):
        s = P.new_state()
        self.assertNotIn("lamp_min", P.config_for(s, 9)["settings"], "no guess goes out before the toy's own value")
        self.assertNotIn("lamp_min", P.tab_rutinler(s))
        form = {"_tab": ["rutinler"], "wake_weekday": ["07:00"], "wake_weekend": ["08:00"], "bedtime": ["19:30"]}
        self.assertNotIn("bedtime_on", P.form_patch(form, s), "an unknown one is not switched off by its missing box")
        self.toy(s, 0, bedtime_on=True, lamp_min=10, her_bday="2026-10-31")
        self.assertIn('name="lamp_min"', P.tab_rutinler(s))
        self.assertIn('value="2026-10-31"', P.tab_oyuncak(s))
        self.assertIs(P.form_patch(form, s)["bedtime_on"], False)
        for bad in ({"lamp_min": 15}, {"lamp_min": True}, {"her_bday": "2099-01-01"}, {"her_bday": "2000-05-05"}, {"bedtime_on": 1}):
            with self.assertRaises(ValueError):
                P.page_change(s, bad)
        P.page_change(s, {"lamp_min": 30, "her_bday": "2025-05-05"})
        rev = P.config_for(s, 0)["rev"]    # the toy fetches it; meanwhile a parent switched bedtime off on the toy
        self.toy(s, rev, bedtime_on=False, lamp_min=30, her_bday="2025-05-05")
        self.assertEqual([s["settings"][k] for k in P.TOY_FIRST], [False, 30, "2025-05-05"])
        self.assertIsNone(P.config_for(s, s["rev"]))

    def test_conflict_toy_wins_per_key(self):
        s = P.new_state()
        P.page_change(s, {"volume": 1, "brightness": 90})
        self.toy(s, 0, volume=2)  # changed on the toy's own screen meanwhile, before it fetched rev 1
        self.assertEqual((s["settings"]["volume"], s["settings"]["brightness"]), (2, 90))
        self.assertEqual(s["rev"], 2)
        self.assertEqual(P.config_for(s, 1)["settings"]["brightness"], 90)

    def test_late_status_acknowledges_not_overrides(self):
        s = P.new_state()
        P.page_change(s, {"volume": 1})  # rev 1
        fetched = P.config_for(s, 0)
        P.page_change(s, {"volume": 2})  # rev 2, while the toy's status for rev 1 is still on its way
        P.toy_report(s, {"rev": fetched["rev"], "settings": fetched["settings"]}, today="2026-11-13")
        self.assertEqual(s["settings"]["volume"], 2, "the toy only acknowledged rev 1")
        self.assertEqual(P.config_for(s, 1)["settings"]["volume"], 2)
        P.toy_report(s, {"rev": 1, "settings": {**fetched["settings"], "calm": True}}, today="2026-11-13")
        self.assertEqual((s["settings"]["volume"], s["settings"]["calm"]), (2, True), "a real toy edit still wins")

    def test_served_snapshots_kept_until_acknowledged(self):
        s = P.new_state()
        s.pop("served")                   # a state file from before snapshots were kept
        P.page_change(s, {"volume": 1})
        fetched = P.config_for(s, 0)       # the GET itself keeps what it handed out
        for v in (2, 1, 2, 1, 2, 1, 2, 1, 2):  # nine more page changes while the toy's status is out
            P.page_change(s, {"volume": v})
        P.page_change(s, {"brightness": 77})
        P.toy_report(s, {"rev": fetched["rev"], "settings": fetched["settings"]}, today="2026-11-13")
        self.assertEqual((s["settings"]["volume"], s["settings"]["brightness"]), (2, 77))
        self.assertNotIn(str(fetched["rev"]), s["served"], "acknowledged: let go")
        self.assertIsNone(P.config_for(s, s["rev"]))

    def test_launchd_plist_takes_any_path(self):
        import plistlib
        run, log = "/Users/x/toys & <games>/server/run.sh", "/Users/x/Library/Logs/a&b.log"
        d = plistlib.loads(L.launchd_plist(run, log))
        self.assertEqual((d["ProgramArguments"], d["StandardOutPath"]), (["/bin/sh", run], log))
        self.assertEqual(d["Label"], "com.unicorn-pet.listener")

    def test_rev_stays_a_uint32(self):
        s = P.new_state()
        for bad in (2**32, -1, 2**64):
            with self.assertRaises(ValueError):
                P.toy_report(s, {"rev": bad})
        s["rev"] = P.REV_MAX
        P.page_change(s, {"calm": True})
        self.assertEqual(s["rev"], 0, "wraps instead of leaving the toy's range")
        with tempfile.TemporaryDirectory() as d:  # a state file an older server wrote with a bad rev
            st = P.Store(Path(d) / "state.json")
            st.save({**P.new_state(), "rev": 2**32, "toy": {"rev": 2**32}})
            self.assertEqual(st.load()["rev"], 1)

    def test_hostile_values_are_escaped_everywhere(self):
        x = '<script>alert(1)</script>"\''
        s = P.new_state()
        today = P.date.today().isoformat()
        s["days"][today] = {"answers": [{"q": k, "a": x[:10], "t": x} for k in P.QKEYS], "stars": 1}
        s["toy"].update(last_seen="2026-11-13T10:00:00+01:00", fw=x, battery=x, plugged=x, update=x, rev=x)
        s["settings"].update(wake_weekday=x, wake_weekend=x, bedtime=x, brightness=x, play_min=x, break_min=x,
                             holiday_ranges=[[x, x]])
        with tempfile.TemporaryDirectory() as d:
            j = Path(d) / "j"
            j.mkdir()
            (j / "2026-11-13.md").write_text(f"# 2026-11-13\n\n## {x} — {x}\n\n{x}\n\n[ses]({x})\n")
            cfg = {"journal": j}
            for html in (P.tab_rutinler(s), P.tab_gunluk(cfg), P.tab_oyuncak(s),
                         P.page(x, "", "oyuncak").decode(), P.login_page(x).decode()):
                self.assertEqual(html.count("<script"), html.count("<script>async"), "only the page's own script")
                self.assertNotIn('"\'', html)

    def test_toy_change_shows_on_page(self):
        s = P.new_state()
        self.toy(s, 4, calm=True, questions={"TEETH_AM": False})
        self.assertTrue(s["settings"]["calm"])
        self.assertFalse(s["settings"]["questions"]["TEETH_AM"])
        self.assertTrue(s["settings"]["questions"]["HAIR"], "a partial questions map keeps the others")
        self.assertEqual(s["rev"], 4)

    def test_questions_merge_per_question(self):
        s = P.new_state()
        P.page_change(s, {"questions": {**s["settings"]["questions"], "TEETH_AM": False}})
        self.toy(s, 0, questions={**s["toy_settings"]["questions"], "WATER": False})
        q = s["settings"]["questions"]
        self.assertEqual((q["TEETH_AM"], q["WATER"], q["HAIR"]), (False, False, True))
        self.assertFalse(P.config_for(s, 0)["settings"]["questions"]["TEETH_AM"], "the toy gets the page's change")

    def test_validation(self):
        s = P.new_state()
        self.toy(s, 1, volume=9, lang="xx", bedtime="25:00", nonsense=1, brightness=200)
        self.assertEqual((s["settings"]["volume"], s["settings"]["lang"], s["settings"]["brightness"]), (0, "tr", 200))
        self.assertNotIn("nonsense", s["settings"])
        for bad in ({"bedtime": "7:00"}, {"brightness": 0}, {"holiday_ranges": [["2026-12-02", "2026-12-01"]]},
                    {"questions": {"NOPE": True}}, {"calm": "yes"}, {"play_min": True}):
            with self.assertRaises(ValueError, msg=bad):
                P.page_change(s, bad)
        for bad in ([], {"rev": -1}, {"rev": "3"}, {"day": {"answers": None}}, {"day": {"answers": 5}}):
            with self.assertRaises(ValueError):
                P.toy_report(s, bad)
        for bad in ("2026-99-99", "2026-02-30", "26-11-13"):
            with self.assertRaises(ValueError, msg=bad):
                P.page_change(s, {"kid_bday": bad})
            with self.assertRaises(ValueError, msg=bad):
                P.page_change(s, {"holiday_ranges": [[bad, "2027-01-01"]]})
        self.toy(s, 1, tv_test=True, tv_test_since="2026-11-01")   # a toy whose firmware still has the TV test
        self.assertNotIn("tv_test", s["settings"])
        with tempfile.TemporaryDirectory() as d:   # and a state file from then
            st = P.Store(Path(d) / "state.json")
            for x in (s["settings"], s["toy_settings"]):
                x["tv_test"] = False
            s["served"] = {"7": {"tv_test": True, "lang": "tr"}}
            st.save(s)
            s = st.load()
        self.assertEqual(s["served"], {"7": {"lang": "tr"}})
        self.assertNotIn("tv_test", {**s["settings"], **s["toy_settings"]})
        self.toy(s, 3, holiday_ranges=[{"2026-01-01": 0, "2026-01-02": 0}])  # not a pair: dropped, no KeyError
        self.assertEqual(s["settings"]["holiday_ranges"], [])
        today = P.date.today().isoformat()  # (the weekly table shows the last seven days)
        P.toy_report(s, {"rev": 3, "day": {"stars": 10 ** 30}}, today=today)
        self.assertEqual(s["days"][today]["stars"], 0, "more stars than questions: not kept")
        s["days"][today]["stars"] = 10 ** 30  # a state file from before: the page still renders
        self.assertIn("Bu hafta", P.tab_rutinler(s))

    def test_status_and_day(self):
        s = P.new_state()
        P.toy_report(s, {"rev": 0, "battery": 55, "plugged": False, "fw": 12, "update": 13, "day": {
            "answers": [{"q": "TEETH_AM", "a": "yes", "t": "07:12"}, {"q": "BAD", "a": "no", "t": "1"}], "stars": 3}},
            today="2026-11-13")
        self.assertEqual({k: s["toy"][k] for k in ("battery", "plugged", "fw", "update", "rev")},
                         {"battery": 55, "plugged": False, "fw": 12, "update": 13, "rev": 0})
        self.assertEqual(s["days"]["2026-11-13"], {"answers": [{"q": "TEETH_AM", "a": "yes", "t": "07:12"}], "stars": 3})
        P.toy_report(s, {"rev": 0, "battery": 500})
        self.assertEqual(s["toy"]["battery"], 55, "out-of-range status is ignored")

    def test_forms(self):
        s = P.new_state()
        f = {"_tab": ["rutinler"], "routines": ["on"], "q_HAIR": ["on"], "wake_weekday": ["06:45"],
             "wake_weekend": ["08:00"], "bedtime": ["20:00"], "holiday_ranges": ["2026-12-24 2027-01-02\n"]}
        patch = P.form_patch(f, s)
        self.assertEqual((patch["questions"]["HAIR"], patch["questions"]["TEETH_AM"], patch["holiday"]),
                         (True, False, False))
        self.assertEqual(patch["holiday_ranges"], [["2026-12-24", "2027-01-02"]])
        self.assertTrue(P.page_change(s, patch))

    def test_login_rate_limit(self):
        a = P.Auth("123456")
        P.time.sleep, sleep = (lambda s: None), P.time.sleep
        try:
            for _ in range(5):
                self.assertIsNone(a.login("10.0.0.9", "000000"))
            self.assertTrue(a.locked("10.0.0.9"))
            self.assertIsNone(a.login("10.0.0.9", "123456"), "locked even with the right PIN")
            sid = a.login("10.0.0.8", "123456")
            self.assertTrue(a.valid(sid))
            self.assertFalse(a.valid("forged"))
        finally:
            P.time.sleep = sleep


class FakeWhisper:
    text = "Evet fırçaladım"

    def transcribe(self, wav):
        return self.text


class Server(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        L.PERSONAL = d / "personal.json"
        L.PERSONAL.write_text(json.dumps({"name": "Test", "listener": "x.local:0",
                                          "journal_dir": str(d / "j")}))
        L.setup()
        L.setup()  # idempotent
        cfg = json.loads(L.PERSONAL.read_text())
        cls.token, cls.pin = cfg["token"], cfg["parent_pin"]
        os.environ["UNICORN_STATE"] = str(d / "state.json")
        os.environ["UNICORN_ANSWERS"] = str(d / "answers")   # never the Mac's real folder
        os.environ["UNICORN_MESSAGES"] = str(d / "messages")
        L.Handler.log_message = lambda *a: None
        cls.srv = L.serve(L.load_config(), FakeWhisper(), 0)
        threading.Thread(target=cls.srv.serve_forever, daemon=True).start()
        cls.url = f"http://127.0.0.1:{cls.srv.server_address[1]}"

    @classmethod
    def tearDownClass(cls):
        cls.srv.shutdown()
        cls.tmp.cleanup()

    def call(self, path, body=None, token=True, **headers):
        h = {"X-Token": self.token} if token else {}
        h.update({k.replace("_", "-"): v for k, v in headers.items()})
        if body is not None:
            h["Content-Type"] = "audio/wav"
        try:
            with urllib.request.urlopen(urllib.request.Request(self.url + path, body, h), timeout=5) as r:
                return r.status, json.loads(r.read()) if "json" in r.headers["Content-Type"] else r.read()
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read())

    def raw(self, method, path, body=None, host="lan.example", **h):
        """-> (status, Location, body, Set-Cookie), redirects not followed."""
        c = http.client.HTTPConnection(*self.srv.server_address[:1], self.srv.server_address[1], timeout=5)
        c.request(method, path, body, {"Host": host, **{k.replace("_", "-"): v for k, v in h.items()}})
        r = c.getresponse()
        out = r.status, r.getheader("Location"), r.read(), r.getheader("Set-Cookie")
        c.close()
        return out

    def login(self):
        st, _, _, cookie = self.raw("POST", "/login", f"pin={self.pin}".encode(),
                                 Content_Type="application/x-www-form-urlencoded")
        self.assertEqual(st, 303)
        self.assertIn("HttpOnly", cookie)
        self.assertIn("SameSite=Strict", cookie)
        return cookie.split(";")[0]

    def test_voice_message_endpoints(self):
        self.assertEqual(self.call("/v1/message?id=5", token=False)[0], 401)
        self.assertEqual(self.call("/v1/message?id=x")[0], 400)
        self.assertEqual(self.call("/v1/message?id=5")[0], 404)
        bot = L.Handler.bot
        bot.background = False
        bot.say = lambda *a, **k: None
        bot.keep(b"UPO1-pack", 111, 9)
        with L.Handler.store.lock:
            mid = L.Handler.store.load()["voice"]["msg"]["id"]
        st, res = self.call("/v1/status", json.dumps({"rev": 0, "settings": {}, "message": 0}).encode())
        self.assertEqual((st, res.get("message")), (200, mid))
        self.assertEqual(self.call(f"/v1/message?id={mid}"), (200, b"UPO1-pack"))
        st, res = self.call("/v1/status", json.dumps({"rev": 0, "settings": {}, "message": mid}).encode())
        self.assertNotIn("message", res)

    def test_parent_page(self):
        self.assertEqual(self.raw("GET", "/")[:2], (303, "/login"))
        self.assertEqual(self.raw("POST", "/login", b"pin=000000x")[0], 401)
        sid = self.login()
        for tab in ("rutinler", "gunluk", "oyuncak"):
            st, _, body, _ = self.raw("GET", f"/?t={tab}", Cookie=sid)
            self.assertEqual(st, 200, tab)
            self.assertIn("Unicorn Pet", body.decode())
        form = "_tab=oyuncak&lang=en&volume=1&brightness=90&play_min=15&break_min=20&shake=on"
        self.assertEqual(self.raw("POST", "/settings", form.encode(), Cookie=sid)[:2], (303, "/?t=oyuncak"))
        st, _, body, _ = self.raw("GET", "/v1/config", X_Token=self.token, X_Config_Rev="0")
        cfg = json.loads(body)
        self.assertEqual((st, cfg["settings"]["lang"], cfg["settings"]["calm"], cfg["settings"]["shake"]),
                         (200, "en", False, True))
        self.assertEqual(self.raw("GET", "/v1/config", X_Token=self.token, X_Config_Rev=str(cfg["rev"]))[0], 304)
        self.assertEqual(self.raw("GET", "/v1/config", X_Config_Rev="0")[0], 401)
        # another site cannot post the form with the parent's cookie
        self.assertEqual(self.raw("POST", "/settings", form.encode(), Cookie=sid, Origin="http://evil.example")[0],
                         403)
        bad = "_tab=oyuncak&lang=xx&volume=1&brightness=90&play_min=15&break_min=20"
        self.assertIn("e=", self.raw("POST", "/settings", bad.encode(), Cookie=sid)[1])
        st, *_ = self.raw("POST", "/v1/status", json.dumps({"rev": cfg["rev"], "settings": cfg["settings"],
                                                              "battery": 80, "plugged": True, "fw": 7}).encode(),
                            X_Token=self.token)
        self.assertEqual(st, 200)
        st, res = self.call("/v1/status", b'{"rev": 0, "settings": {}}')
        self.assertEqual((st, res["zone"]), (200, ""), "every reply says the zone")
        self.assertEqual(self.raw("POST", "/v1/status", b"{nope", X_Token=self.token)[0], 400)
        for shape in ({"day": {"answers": None}}, {"settings": []}, {"rev": 1, "day": {"answers": [None]}}):
            self.assertIn(self.raw("POST", "/v1/status", json.dumps(shape).encode(), X_Token=self.token)[0], (200, 400),
                          shape)
        self.assertEqual(self.raw("POST", "/v1/status", b'{"day": {"answers": null}}', X_Token=self.token)[0], 400)
        self.assertIn("%80", self.raw("GET", "/?t=oyuncak", Cookie=sid)[2].decode())
        self.assertEqual(self.raw("POST", "/logout", b"", Cookie=sid)[0], 303)
        self.assertEqual(self.raw("GET", "/", Cookie=sid)[:2], (303, "/login"))

    def test_slow_clients_time_out_and_are_bounded(self):
        old, L.Handler.timeout = L.Handler.timeout, 0.5
        srv = L.Server(("127.0.0.1", 0), L.Handler, max_connections=2)
        threading.Thread(target=srv.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True).start()
        try:
            slow = [socket.create_connection(srv.server_address, timeout=3) for _ in range(2)]
            for c in slow:  # one body byte of the promised hundred, then nothing
                c.sendall(b"POST /login HTTP/1.1\r\nContent-Length: 100\r\n\r\nx")
            time.sleep(0.2)
            with socket.create_connection(srv.server_address, timeout=3) as c:
                c.sendall(b"GET /v1/ping HTTP/1.1\r\n\r\n")
                try:
                    self.assertEqual(c.recv(100), b"", "a third at once is closed, not queued")
                except ConnectionResetError:
                    pass
            t0 = time.monotonic()
            for c in slow:
                self.assertEqual(c.recv(100), b"", "dropped after the socket timeout")
                c.close()
            self.assertLess(time.monotonic() - t0, 2)
            time.sleep(0.1)
            h = http.client.HTTPConnection("127.0.0.1", srv.server_address[1], timeout=3)
            h.request("GET", "/v1/ping", headers={"X-Token": self.token})
            self.assertEqual(h.getresponse().status, 200, "the slots are free again")
            h.close()
        finally:
            srv.shutdown()
            srv.server_close()
            L.Handler.timeout = old

    def test_setup_file(self):
        self.assertEqual(stat.S_IMODE(os.stat(L.PERSONAL).st_mode), 0o600)
        cfg = json.loads(L.PERSONAL.read_text())
        self.assertGreaterEqual(len(cfg["token"]), 24)
        self.assertRegex(cfg["parent_pin"], r"^\d{6}$")
        self.assertEqual(cfg["name"], "Test")

    def test_ping_and_token(self):
        self.assertEqual(self.call("/v1/ping"), (200, {"ok": True, "server": "unicorn-listener", "version": 1}))
        self.assertEqual(self.call("/v1/ping", token=False)[0], 401)
        self.assertEqual(self.call("/v1/ping", X_Token="wrong", token=False)[0], 401)

    def test_answer(self):
        speech = wav_bytes(tone(0.8, -25, 1, 4))
        self.assertEqual(self.call("/v1/answer", speech, X_Question="TEETH_AM", X_Kind="yesno"),
                         (200, {"answer": "yes", "text": "Evet fırçaladım"}))
        self.assertEqual(self.call("/v1/answer", wav_bytes([0] * 64000), X_Question="TEETH_AM", X_Kind="yesno"),
                         (200, {"answer": "silent", "text": ""}))
        self.assertEqual(self.call("/v1/answer", speech, X_Question="NOPE", X_Kind="yesno")[0], 400)
        self.assertEqual(self.call("/v1/answer", wav_bytes([0] * 100, rate=8000), X_Question="TEETH_AM",
                                   X_Kind="yesno")[0], 400)
        # over 1 MB is refused from the header alone, before the body is read
        with socket.create_connection(self.srv.server_address) as c:
            c.sendall(f"POST /v1/answer HTTP/1.1\r\nX-Token: {self.token}\r\nContent-Length: 2000000\r\n\r\n".encode())
            self.assertIn(b" 413 ", c.recv(200))
        self.assertEqual(self.call("/v1/answer", speech, token=False, X_Question="TEETH_AM", X_Kind="yesno")[0], 401)

    def test_keep_answers(self):
        speech = wav_bytes(tone(0.8, -25, 1, 4))
        d = L.Handler.cfg["answers"]
        L.Handler.cfg["keep_answers"] = 0      # off by default: nothing is kept
        self.call("/v1/answer", speech, X_Question="TEETH_AM", X_Kind="yesno", X_Recorded_At="2026-11-13T07:00:00+01:00")
        self.assertFalse(d.exists() and any(d.iterdir()))
        L.Handler.cfg["keep_answers"] = 2
        for m in range(3):
            st, res = self.call("/v1/answer", speech, X_Question="TEETH_AM", X_Kind="yesno",
                                X_Recorded_At=f"2026-11-13T07:0{m + 1}:00+01:00")
            self.assertEqual(st, 200)
        wavs = sorted(p.name for p in d.glob("*.wav"))
        self.assertEqual(wavs, ["2026-11-13_070200_TEETH_AM_yes.wav", "2026-11-13_070300_TEETH_AM_yes.wav"])
        self.assertEqual((d / "2026-11-13_070300_TEETH_AM_yes.txt").read_text(), "Evet fırçaladım")
        self.assertEqual(len(list(d.glob("*.txt"))), 2)
        self.assertEqual(d.stat().st_mode & 0o777, 0o700)
        L.Handler.cfg["keep_answers"] = 0

    def test_journal(self):
        speech = wav_bytes(tone(0.8, -25, 1, 4))
        st, res = self.call("/v1/answer", speech, X_Question="HAPPY", X_Kind="open",
                            X_Recorded_At="2026-11-13T19:05:07+01:00")
        self.assertEqual((st, res["answer"]), (200, "said"))
        st, res = self.call("/v1/journal", speech, X_Question="HAPPY", X_Recorded_At="2026-11-13T19:05:07+01:00")
        self.assertEqual((st, res), (200, {"ok": True, "text": "Evet fırçaladım"}))
        j = L.Handler.cfg["journal"]
        md = (j / "2026-11-13.md").read_text()
        self.assertEqual(md.count("## 19:05 — Test, bugün seni en çok ne mutlu etti?"), 2, md)
        self.assertTrue((j / "2026-11-13_190507.wav").exists() and (j / "2026-11-13_190507-1.wav").exists())
        self.assertIn("[ses](2026-11-13_190507-1.wav)", md)
        self.assertEqual([len(items) for _, items in P.journal_entries(j)], [2])
        self.assertFalse(P.journal_delete(j, "../personal.json"))
        self.assertTrue(P.journal_delete(j, "2026-11-13_190507.wav"))
        self.assertFalse((j / "2026-11-13_190507.wav").exists())
        self.assertEqual(P.journal_entries(j)[0][1][0][3], "2026-11-13_190507-1.wav")
        self.assertTrue(P.journal_delete(j, "2026-11-13_190507-1.wav"))
        self.assertEqual(P.journal_entries(j), [], "an empty day's file goes too")


class HolidayCap(unittest.TestCase):
    def test_holiday_ranges_capped_at_the_toys_four(self):
        import parent
        four = [["2026-01-0%d" % i, "2026-01-0%d" % i] for i in range(1, 5)]
        five = four + [["2026-02-01", "2026-02-02"]]
        self.assertTrue(parent._valid("holiday_ranges", four))
        self.assertFalse(parent._valid("holiday_ranges", five))


class LoveButton(unittest.TestCase):
    """The toy box's ANNE BABA presses: counted in the status, new ones sent to Telegram once."""

    def test_news_counts_only_new_presses(self):
        self.assertEqual(L.love_news(None, 40), 0)    # the first report: nothing to compare
        self.assertEqual(L.love_news(40, 43), 3)
        self.assertEqual(L.love_news(43, 43), 0)
        self.assertEqual(L.love_news(43, 10), 0)      # an older save restored: no message, the count follows it
        self.assertIn("3 kez", L.love_text(3, 43))
        self.assertIn("toplam 43", L.love_text(3, 43))

    def test_status_keeps_the_count(self):
        s = P.new_state()
        P.toy_report(s, {"rev": 0, "settings": {}, "love": 12}, today="2026-12-06")
        self.assertEqual(s["toy"]["love"], 12)
        P.toy_report(s, {"rev": 0, "settings": {}, "love": "lots"}, today="2026-12-06")
        self.assertEqual(s["toy"]["love"], 12)        # a wrong type is ignored
        self.assertIn("12 kez", P.tab_oyuncak(s))

    def test_telegram_needs_a_token_and_never_blocks(self):
        self.assertIsNone(L.telegram({}, "x"))
        self.assertIsNone(L.telegram({"telegram_token": "t"}, "x"))
        sent = []

        class Fake:
            def __init__(self, req, timeout): sent.append((req.full_url, req.data))
            def __enter__(self): return self
            def __exit__(self, *a): return False
            def read(self): return b"{}"
        real, L.urllib.request.urlopen = L.urllib.request.urlopen, Fake
        try:
            th = L.telegram({"telegram_token": "TOKEN", "telegram_chat": "-100", "telegram_thread": 7}, "hi")
            th.join(2)
        finally:
            L.urllib.request.urlopen = real
        self.assertEqual(len(sent), 1)
        self.assertTrue(sent[0][0].endswith("/botTOKEN/sendMessage"))
        self.assertIn(b"message_thread_id=7", sent[0][1])


class VoiceMessages(unittest.TestCase):
    """server/voicebot.py with Telegram faked: pairing, a message to the toy, "Dinlendi" once."""
    PARENT, OTHER, STRANGER = 111, 222, 999

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = Path(self.tmp.name)
        self.store = P.Store(d / "state.json")
        self.sent, self.calls, self.updates = [], [], []

        def api(method, net_timeout=15, **f):
            self.calls.append(method)
            if method == "sendMessage":
                self.sent.append((f["chat_id"], f["text"], f.get("reply_to_message_id")))
                return {}
            if method == "getFile":
                return {"file_path": "voice/file_1.oga"}
            if method == "getUpdates":
                ups, self.updates = self.updates, []
                return ups
            raise AssertionError(method)
        self.bot = VB.VoiceBot({"voice_bot": {"token": "T"}, "messages": d / "messages"}, self.store, api=api,
                               fetch=lambda path: b"OGG:" + path.encode(), convert=lambda data: b"UPO1" + data)
        self.bot.background = False

    def tearDown(self):
        self.tmp.cleanup()

    def msg(self, uid, text=None, voice=None, chat_type="private", mid=5):
        m = {"message_id": mid, "from": {"id": uid}, "chat": {"id": uid, "type": chat_type}}
        if text is not None:
            m["text"] = text
        if voice is not None:
            m["voice"] = voice
        return m

    def state(self):
        return self.store.load()

    def pair(self, uid):
        self.bot.handle(self.msg(uid, self.bot.new_code()))

    def test_pairing_takes_the_one_time_code_only(self):
        self.bot.handle(self.msg(self.STRANGER, "merhaba"))
        self.assertEqual(self.sent[-1][1], VB.T_ASK_CODE)
        code = self.bot.new_code()
        self.assertEqual(self.bot.code_shown()[0], code)
        self.bot.handle(self.msg(self.STRANGER, "çüş"))         # not ASCII: refused, no crash
        self.bot.handle(self.msg(self.STRANGER, "١٢٣٤٥٦"))       # digits, but not ASCII ones
        self.bot.handle(self.msg(self.PARENT, code, chat_type="group"))   # groups: never
        self.assertEqual(self.state().get("voice", {}).get("parents", []), [])
        self.bot.handle(self.msg(self.PARENT, f" {code} "))
        self.assertEqual(self.state()["voice"]["parents"], [self.PARENT])
        self.assertEqual(self.sent[-1], (self.PARENT, VB.T_PAIRED, None))
        self.assertEqual(self.bot.code_shown(), ("", 0))           # used up
        self.bot.handle(self.msg(self.STRANGER, code))
        self.assertEqual(self.state()["voice"]["parents"], [self.PARENT])
        self.pair(self.OTHER)                                     # a second phone: the first one hears of it
        self.assertEqual(self.state()["voice"]["parents"], [self.PARENT, self.OTHER])
        self.assertIn((self.PARENT, VB.T_NEW_PHONE, None), self.sent)

    def test_wrong_codes_close_pairing_for_everyone(self):
        code = self.bot.new_code()
        for i in range(50):                                       # /start and chatter are not tries
            self.bot.handle(self.msg(1000 + i, "/start" if i % 2 else "selam"))
        self.assertEqual(self.bot.code_shown()[0], code)
        wrong = [f"{i:06d}" for i in range(VB.WRONG_MAX + 1) if f"{i:06d}" != code][:VB.WRONG_MAX]
        for i, w in enumerate(wrong):
            self.bot.handle(self.msg(2000 + i, w))
        n = len(self.sent)
        self.bot.handle(self.msg(self.STRANGER, "/start"))
        self.assertEqual(len(self.sent), n)                       # locked: strangers get silence
        self.bot.handle(self.msg(self.PARENT, code))
        self.assertEqual(self.state().get("voice", {}).get("parents", []), [])

    def test_a_voice_message_reaches_the_toy_and_her_listening_is_told_once(self):
        self.bot.handle(self.msg(self.STRANGER, voice={"file_id": "f", "file_size": 10}))
        self.assertNotIn("getFile", self.calls)                   # not paired: nothing fetched
        self.pair(self.PARENT)
        self.bot.handle(self.msg(self.PARENT, "selam"))
        self.assertEqual(self.sent[-1][1], VB.T_VOICE_ONLY)
        self.bot.handle(self.msg(self.PARENT, voice={"file_id": "f", "file_size": VB.MAX_FILE + 1}))
        self.assertEqual(self.sent[-1][1], VB.T_TOO_BIG)
        self.assertNotIn("getFile", self.calls)
        self.bot.handle(self.msg(self.PARENT, voice={"file_id": "f", "file_size": 900}, mid=41))
        self.assertEqual(self.sent[-1], (self.PARENT, VB.T_GOT, 41))
        s = self.state()
        mid = s["voice"]["msg"]["id"]
        self.assertTrue(1 <= mid <= VB.MSG_ID_MAX)
        self.assertEqual(self.bot.message(s, mid), b"UPO1OGG:voice/file_1.oga")
        self.assertIsNone(self.bot.message(s, mid + 1))
        self.assertEqual(self.bot.status(s, {"message": 0}), {"message": mid})   # offered
        self.assertEqual(self.bot.status(s, {"message": mid}), {})               # she has it
        n = len(self.sent)
        self.assertEqual(self.bot.status(s, {"message": mid, "message_played": mid}), {})
        self.assertEqual(self.sent[n:], [(self.PARENT, VB.T_HEARD, 41)])
        self.bot.status(s, {"message": mid, "message_played": mid})
        self.assertEqual(len(self.sent), n + 1)                   # once
        self.assertEqual(s["voice"]["toy_played"], mid)           # a new id never starts out as heard
        self.store.save(s)
        self.assertEqual(self.bot.status(s, {"message": 0, "message_played": mid}), {"message": mid})   # a restart: again
        s["toy"]["plugged"] = False                               # a newer one goes before it; on battery: said so
        self.store.save(s)
        self.bot.handle(self.msg(self.PARENT, voice={"file_id": "g"}, mid=42))
        s2 = self.state()
        self.assertNotEqual(s2["voice"]["msg"]["id"], mid)
        self.assertEqual(self.sent[-1], (self.PARENT, VB.T_GOT + VB.T_BATTERY, 42))
        self.assertIsNotNone(self.bot.message(s2, mid))
        self.bot.keep(b"3", None, None, "Anne" * 5 + "abcğ")      # the name: whole characters, 24 bytes at most
        new = self.bot.keep(b"4", None, None, "Anne")
        s4 = self.state()                                         # the last three stay, the first one is gone
        self.assertFalse((Path(self.tmp.name) / "messages" / f"{mid}.bin").exists())
        self.assertIsNone(self.bot.message(s4, mid))
        ids = [m["id"] for m in VB.kept(s4["voice"], "msg")]
        self.assertEqual((len(ids), ids[0]), (3, new))
        offer = self.bot.status(s4, {"messages": []})["messages"]   # a toy that keeps a list: oldest first, with names
        self.assertEqual([m["id"] for m in offer], ids[::-1])
        self.assertEqual([m["by"] for m in offer], ["", "Anne" * 5 + "abc", "Anne"])
        n = len(self.sent)
        got = [{"id": ids[0], "played": False}, {"id": ids[2], "played": True}]
        self.assertEqual([m["id"] for m in self.bot.status(s4, {"messages": got})["messages"]], [ids[1]])
        self.assertEqual(self.sent[n:], [(self.PARENT, VB.T_HEARD, 42)])   # an older one heard: its sender is told
        self.assertEqual([m["played"] for m in self.bot.status(s4, {"messages": []})["messages"]], [True, False, False])
        self.assertEqual(len(self.sent), n + 1)
        self.assertEqual(self.bot.status(s4, {"messages": [{"id": i} for i in ids]}), {})
        self.bot.status(s4, {"messages": ["x", {"id": "y"}, None]})   # a wrong shape: nothing happens

    def test_a_dropped_download_is_tried_once_more(self):
        self.pair(self.PARENT)
        drops = [OSError("blip")]
        real = self.bot.fetch
        self.bot.fetch = lambda path: (_ for _ in ()).throw(drops.pop()) if drops else real(path)
        self.bot.retry_pause = 0
        self.bot.handle(self.msg(self.PARENT, voice={"file_id": "f"}))
        self.assertEqual(self.sent[-1][1], VB.T_GOT)

    def test_hearts_reach_the_toy_and_are_forgotten_once_opened(self):
        self.bot.handle(self.msg(self.STRANGER, "❤️❤️"))
        self.assertNotIn("hearts", self.state().get("voice", {}))   # strangers: no hearts
        self.pair(self.PARENT)
        self.bot.handle(self.msg(self.PARENT, "❤️❤️❤️ seni seviyoruz"))
        self.assertEqual(self.sent[-1][1], VB.T_HEARTS_SENT.format(n=3))
        s = self.state()
        h = s["voice"]["hearts"]
        self.assertEqual(self.bot.status(s, {"hearts": 0}), {"hearts": {"id": h["id"], "n": 3}})
        self.assertEqual(self.bot.status(s, {"hearts": h["id"]}), {})       # she has them
        self.store.save(s)
        self.bot.add_hearts(2)                                            # more before she opened them
        s = self.state()
        h2 = s["voice"]["hearts"]
        self.assertNotEqual(h2["id"], h["id"]); self.assertEqual(h2["n"], 5)
        self.assertEqual(self.bot.status(s, {"hearts": h["id"], "hearts_seen": h["id"]}),   # an old opening:
                         {"hearts": {"id": h2["id"], "n": 5}})                              # the new ones stay
        n = len(self.sent)
        self.assertEqual(self.bot.status(s, {"hearts": h2["id"], "hearts_seen": h2["id"]}), {})
        self.assertIsNone(s["voice"]["hearts"])
        self.assertEqual(self.sent[n:], [(self.PARENT, VB.T_HEARTS_SEEN, None)])
        self.assertEqual(self.bot.status(s, {"hearts": h2["id"], "hearts_seen": h2["id"]}), {})
        self.assertEqual(len(self.sent), n + 1)

    def test_a_message_that_does_not_convert_is_reported(self):
        self.pair(self.PARENT)
        self.bot.convert = lambda data: (_ for _ in ()).throw(ValueError("bad"))
        self.bot.handle(self.msg(self.PARENT, voice={"file_id": "f"}))
        self.assertEqual(self.sent[-1][1], VB.T_FAILED)
        self.assertNotIn("msg", self.state().get("voice", {}))

    def test_updates_are_handled_once_even_when_one_fails(self):
        self.updates = [{"update_id": 7, "message": "not a dict"}, {"update_id": 8, "message": self.msg(self.STRANGER, "x")}]
        real, self.bot.handle = self.bot.handle, lambda m: (_ for _ in ()).throw(KeyError()) if m == "not a dict" else real(m)
        self.bot.poll_once(timeout=0)
        self.assertEqual(self.state()["voice"]["offset"], 9)
        self.assertEqual(self.sent[-1][1], VB.T_ASK_CODE)

    def test_no_child_name_in_what_the_bot_says(self):
        for k, v in vars(VB).items():
            if k.startswith("T_"):
                self.assertNotIn("{", v.replace("{n}", "").replace("{code}", ""), k)   # nothing filled in from the config (a count is fine)

    @unittest.skipUnless(__import__("shutil").which("ffmpeg"), "ffmpeg")
    def test_a_voice_note_becomes_a_pack_the_toy_reads(self):
        import subprocess
        ogg = subprocess.run(["ffmpeg", "-loglevel", "error", "-f", "lavfi", "-i", "sine=f=440:d=2:sample_rate=48000",
                              "-c:a", "libopus", "-f", "ogg", "pipe:1"], capture_output=True, check=True).stdout
        pack = VB.to_pack(ogg)
        self.assertEqual(pack[:4], b"UPO1")
        n, per = struct.unpack_from("<HH", pack, 4)
        self.assertEqual((n, per), (1, 1))
        off, size = struct.unpack_from("<II", pack, 8)
        samples = VB.voice.ogg_samples(pack[off:off + size])
        self.assertTrue(1.5 * 16000 < samples < 2.5 * 16000, samples)
        with self.assertRaises(ValueError):
            VB.to_pack(b"not ogg at all")


def decrypt(body, phone, auth):
    """RFC 8291 on the phone's side: what its browser does with a push (the test's check of push.encrypt)."""
    import hashlib
    import hmac as H
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    mac = lambda k, d: H.new(k, d, hashlib.sha256).digest()  # noqa: E731
    salt, rs, idlen = body[:16], *struct.unpack(">IB", body[16:21])
    as_pub = body[21:21 + idlen]
    shared = phone.exchange(ec.ECDH(), ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), as_pub))
    ikm = mac(mac(auth, shared), b"WebPush: info\x00" + W.raw_public(phone) + as_pub + b"\x01")
    prk = mac(salt, ikm)
    plain = AESGCM(mac(prk, b"Content-Encoding: aes128gcm\x00\x01")[:16]).decrypt(
        mac(prk, b"Content-Encoding: nonce\x00\x01")[:12], body[21 + idlen:], None)
    assert rs == 4096 and plain.endswith(b"\x02")
    return plain[:-1]


class WebPush(unittest.TestCase):
    def test_rfc8291_test_vector(self):     # RFC 8291 Appendix A, byte for byte
        from cryptography.hazmat.primitives.asymmetric import ec
        priv = lambda b: ec.derive_private_key(int.from_bytes(W.unb64u(b), "big"), ec.SECP256R1())  # noqa: E731
        body = W.encrypt(b"When I grow up, I want to be a watermelon",
                         W.unb64u("BCVxsr7N_eNgVRqvHtD0zTZsEc6-VV-JvLexhqUzORcxaOzi6-AYWXvTBHm4bjyPjs7Vd8pZGH6SRpkNtoIAiw4"),
                         W.unb64u("BTBZMqHH6r4Tts7J_aSIgg"), salt=W.unb64u("DGv6ra1nlYgDCS1FRnbzlw"),
                         eph=priv("yfWPiYE-n46HLnH0KqZOF1fJJU3MYrct3AELtAQ-oRw"))
        self.assertEqual(W.b64u(body), "DGv6ra1nlYgDCS1FRnbzlwAAEABBBP4z9KsN6nGRTbVYI_c7VJSPQTBtkgcy27mlmlMoZIIgDll6e3vCYLocInmYWAmS"
                         "6TlzAC8wEqKK6PBru3jl7A_yl95bQpu6cVPTpK4Mqgkf1CXztLVBSt2Ks3oZwbuwXPXLWyouBWLVWGNWQexSgSxsj_Qulcy4a-fN")
        ua = priv("q1dXpw3UpT5VOmu_cf_v6ih07Aems3njxI-JWgLcM94")
        self.assertEqual(decrypt(body, ua, W.unb64u("BTBZMqHH6r4Tts7J_aSIgg")), b"When I grow up, I want to be a watermelon")

    def test_the_key_is_made_once_and_kept_private(self):
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / "k" / "vapid.pem"
            a = W.load_key(f)
            self.assertEqual(stat.S_IMODE(f.stat().st_mode), 0o600)
            self.assertEqual(W.raw_public(W.load_key(f)), W.raw_public(a))


class FamilyPage(unittest.TestCase):
    """The family page end to end over real HTTP: the front (family_front.py, the home server's) in front of the
    listener's /family/* (family.py): pairing with the one-time code, nothing without the cookie, the photo."""
    HOST, KEY = "fam.example", "k" * 43
    tone = None

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = Path(self.tmp.name)
        self.store = P.Store(d / "state.json")
        st = self.store.load()
        st.setdefault("voice", {})["parents"] = [111]
        self.store.save(st)
        self.sent = []

        def api(method, net_timeout=15, **f):
            self.sent.append((f["chat_id"], f["text"]))
            return {}
        cfg = {"voice_bot": {"token": "T"}, "messages": d / "messages", "family": {"key": self.KEY, "host": self.HOST},
               "token": "toy"}
        self.vapid = W.load_key(d / "vapid.pem")
        self.bot = VB.VoiceBot(cfg, self.store, api=api)
        self.bot.background = False
        self.spoken, self.mute = [], False

        def speak(text):                   # her voice without ElevenLabs: a short tone, the same every time
            if self.mute:
                raise SystemExit("ELEVENLABS_API_KEY is not set")
            self.spoken.append(text)
            if not FamilyPage.tone:
                FamilyPage.tone = V.ffmpeg(["-f", "lavfi", "-i", "sine=f=440:r=16000", "-t", "0.3", "-ac", "1", *V.OPUS,
                                            "pipe:1"], b"")
            return FamilyPage.tone
        self.routines = C.Builder(self.store, d / "custom.bin", "Kuzu", speak=speak)
        self.routines.background = False
        H = type("H", (L.Handler,), {"cfg": cfg, "store": self.store, "bot": self.bot, "custom": self.routines,
                                     "fam": F.Family(cfg, self.store, self.bot, self.routines, self.vapid),
                                     "log_message": lambda *a: None})
        self.mac = L.Server(("127.0.0.1", 0), H)
        self.mac_url = f"http://127.0.0.1:{self.mac.server_address[1]}"
        self.srv = FF.serve({"host": self.HOST, "mac": self.mac_url, "key": self.KEY}, port=0)
        for s in (self.mac, self.srv):
            threading.Thread(target=s.serve_forever, daemon=True).start()
        self.orig_pack = F.voicebot.to_pack
        self.orig_open = W._open

    def tearDown(self):
        F.voicebot.to_pack = self.orig_pack
        W._open = self.orig_open
        for s in (self.srv, self.mac):
            s.shutdown()
            s.server_close()
        self.tmp.cleanup()

    def req(self, method, path, body=None, ctype="application/json", cookie=None, origin=True, port=None, **more):
        c = http.client.HTTPConnection("127.0.0.1", port or self.srv.server_address[1], timeout=20)
        h = {"Content-Type": ctype} if body is not None else {}
        if origin:
            h["Origin"] = "https://" + self.HOST
        if cookie:
            h["Cookie"] = cookie
        h.update({k.replace("_", "-"): v for k, v in more.items()})
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
        c.request(method, path, body=body, headers=h)
        r = c.getresponse()
        data = r.read()
        c.close()
        return r.status, r.getheader("Set-Cookie"), data

    def paired(self, label="Anne"):
        st, ck, _ = self.req("POST", "/api/pair", {"code": self.bot.new_code(), "label": label})
        self.assertEqual(st, 200)
        for part in ("Secure", "HttpOnly", "SameSite=Lax", "Path=/"):
            self.assertIn(part, ck)
        return ck.split(";")[0]

    def test_static_pages_carry_the_security_headers(self):
        c = http.client.HTTPConnection("127.0.0.1", self.srv.server_address[1], timeout=10)
        for path in ("/", "/app.js", "/app.css", "/icon.svg"):
            c.request("GET", path)
            r = c.getresponse()
            r.read()
            self.assertEqual(r.status, 200, path)
            self.assertIn("default-src 'self'", r.getheader("Content-Security-Policy"))
            self.assertEqual(r.getheader("X-Content-Type-Options"), "nosniff")
        for path in ("/v1/status", "/v1/message?id=1", "/family/state", "/settings", "/../family.py", "/login"):
            c.request("GET", path)         # nothing of the listener is reachable through the front
            r = c.getresponse()
            r.read()
            self.assertEqual(r.status, 404, path)
        c.close()

    def test_the_macs_side_wants_the_key(self):
        mac = self.mac.server_address[1]
        self.assertEqual(self.req("GET", "/family/state", port=mac)[0], 404)
        self.assertEqual(self.req("GET", "/family/state", port=mac, X_Family_Key="wrong")[0], 404)
        self.assertEqual(self.req("POST", "/family/pair", {"code": self.bot.new_code()}, port=mac)[0], 404)
        self.assertEqual(self.req("GET", "/family/state", port=mac, X_Family_Key=self.KEY)[0], 401)   # no phone
        self.assertEqual(self.req("POST", "/family/nope", {}, port=mac, X_Family_Key=self.KEY)[0], 404)

    def test_pairing_and_the_cookie(self):
        self.assertEqual(self.req("GET", "/api/state")[0], 401)
        self.assertEqual(self.req("POST", "/api/heart", {"n": 1})[0], 401)
        self.assertEqual(self.req("POST", "/api/pair", {"code": "123456", "label": "x"})[0], 401)   # no code shown
        code = self.bot.new_code()
        wrong = f"{(int(code) + 1) % 10**6:06d}"
        self.assertEqual(self.req("POST", "/api/pair", {"code": wrong, "label": "x"})[0], 401)
        self.assertEqual(self.req("POST", "/api/pair", {"code": code, "label": "x"}, origin=False)[0], 403)
        st, ck, _ = self.req("POST", "/api/pair", {"code": code, "label": "Anne <b>"})
        self.assertEqual(st, 200)
        cookie = ck.split(";")[0]
        self.assertTrue(cookie.startswith("__Host-dev="))
        self.assertEqual(self.req("POST", "/api/pair", {"code": code, "label": "y"})[0], 401)   # used up
        devs = self.store.load()["family"]["devices"]
        self.assertEqual([d["label"] for d in devs], ["Anne b"])
        self.assertNotIn(cookie.split("=", 1)[1], json.dumps(devs))       # only its hash is kept
        self.assertIn((111, F.T_NEW_WEB.format(label="Anne b")), self.sent)
        st, _, body = self.req("GET", "/api/state", cookie=cookie)
        self.assertEqual((st, json.loads(body)["label"]), (200, "Anne b"))
        self.assertEqual(self.req("GET", "/api/state", cookie="__Host-dev=forged")[0], 401)
        st, ck, _ = self.req("POST", "/api/forget", b"", cookie=cookie)
        self.assertEqual(st, 200)
        self.assertIn("Max-Age=0", ck)
        self.assertEqual(self.req("GET", "/api/state", cookie=cookie)[0], 401)

    def test_hearts_voice_and_refusals(self):
        ck = self.paired()
        self.assertEqual(self.req("POST", "/api/heart", {"n": 3}, cookie=ck, origin=False)[0], 403)
        self.assertEqual(self.req("POST", "/api/heart", {"n": 0}, cookie=ck)[0], 400)
        self.assertEqual(self.req("POST", "/api/heart", {"n": 51}, cookie=ck)[0], 400)
        st, _, body = self.req("POST", "/api/heart", {"n": 3}, cookie=ck)
        self.assertEqual((st, json.loads(body)["hearts"]), (200, 3))
        self.assertEqual(self.store.load()["voice"]["hearts"]["n"], 3)
        self.assertEqual(self.req("POST", "/api/voice", b"x", ctype="text/plain", cookie=ck)[0], 415)
        got = []
        F.voicebot.to_pack = lambda data, fmt: got.append((data, fmt)) or b"UPO1pack"
        st, _, body = self.req("POST", "/api/voice", b"WEBM", ctype="audio/webm;codecs=opus", cookie=ck)
        self.assertEqual(st, 200)
        self.assertEqual(got, [(b"WEBM", "matroska")])
        mid = json.loads(body)["id"]
        self.assertEqual(self.store.load()["voice"]["msg"]["chat"], None)
        self.assertEqual(json.loads(self.req("GET", "/api/state", cookie=ck)[2])["message"], "bekliyor")
        F.voicebot.to_pack = lambda data, fmt: (_ for _ in ()).throw(ValueError("bad"))
        self.assertEqual(self.req("POST", "/api/voice", b"junk", ctype="audio/mp4", cookie=ck)[0], 422)
        self.assertEqual(self.store.load()["voice"]["msg"]["id"], mid)

    def test_settings_from_the_phone(self):
        ck = self.paired()
        self.store.save({**self.store.load(), **{k: v for k, v in P.new_state().items() if k not in self.store.load()}})
        st, _, body = self.req("GET", "/api/settings", cookie=ck)
        self.assertEqual(st, 200)
        d = json.loads(body)
        self.assertEqual(set(d["settings"]), set(F.SETTINGS) - set(P.TOY_FIRST), "those once the toy told them")
        with self.store.lock:              # her week: marks only, never what she said
            s = self.store.load()
            today = L.datetime.now().date().isoformat()
            s["days"][today] = {"stars": 1, "answers": [{"q": "TEETH_AM", "a": "yes", "t": "07:10"}, {"q": "HAPPY", "a": "said", "t": "19:01"},
                                                        {"q": "HAIR", "a": "<weird>", "t": "07:20"}, {"q": "C1", "a": "yes", "t": "08:00"}]}
            self.store.save(s)
        week = json.loads(self.req("GET", "/api/settings", cookie=ck)[2])["week"]
        self.assertEqual((len(week["days"]), week["days"][0]), (7, {"date": today, "stars": 1, "answers": {
            "TEETH_AM": ["✓", "07:10"], "HAPPY": ["✓", "19:01"], "HAIR": ["?", "07:20"]}}))
        rev = self.store.load()["rev"]
        self.assertEqual(self.req("POST", "/api/settings", {"bedtime": "20:15", "volume": 1}, cookie=ck)[0], 200)
        st = self.store.load()
        self.assertEqual((st["settings"]["bedtime"], st["settings"]["volume"], st["rev"]), ("20:15", 1, rev + 1))
        self.assertTrue(json.loads(self.req("GET", "/api/settings", cookie=ck)[2])["pending"])
        for bad in ({"bedtime": "25:00"}, {"tv_test": True}, {"volume": "1"}, [1], {"holiday_ranges": [["2026-01-05", "2026-01-01"]]}):
            self.assertEqual(self.req("POST", "/api/settings", bad, cookie=ck)[0], 400, bad)
        self.assertEqual(self.store.load()["rev"], rev + 1)        # none of them saved
        self.assertEqual(self.req("POST", "/api/settings", {"volume": 2}, cookie=ck, origin=False)[0], 403)
        self.assertIn(["Europe/Istanbul", "Türkiye"], json.loads(self.req("GET", "/api/settings", cookie=ck)[2])["zones"])
        self.assertEqual(self.req("POST", "/api/settings", {"zone": "Europe/Istanbul"}, cookie=ck)[0], 200)
        self.assertEqual(self.req("GET", "/api/settings")[0], 401)

    def test_the_toys_wifi_from_the_page(self):
        ck = self.paired()
        get = lambda: json.loads(self.req("GET", "/api/wifi", cookie=ck)[2])
        post = lambda body: self.req("POST", "/api/wifi", body, cookie=ck)
        self.assertFalse(get()["known"])                     # no report yet (or an older toy): nothing to change
        self.assertEqual(post({"add": "Nine", "pass": "12345678"})[0], 400)
        report = {"wifi": {"nets": [{"ssid": "Ev"}, {"ssid": "Okul", "fixed": True}], "on": "Ev", "seq": 0}}
        with self.store.lock:
            state = self.store.load()
            self.assertEqual(WF.status(state, report), {})   # nothing waiting
            self.store.save(state)
        d = get()
        self.assertEqual((d["known"], d["on"], [n["ssid"] for n in d["nets"]], d["pending"]), (True, "Ev", ["Ev", "Okul"], []))
        for bad in ({"add": "Nine", "pass": "kısa"}, {"add": "Nine", "pass": "x" * 64}, {"add": "", "pass": ""},
                    {"add": "x" * 33}, {"add": "a\nb"}, {"add": "Ev", "pass": "yenisifre1"},   # the one she is on
                    {"del": "Ev"}, {"del": "Okul"}, {"add": "N", "del": "N"}, ["Nine"]):
            self.assertEqual(post(bad)[0], 400, bad)
        st, _, body = post({"add": "Nine", "pass": "anneanne1"})
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(body)["pending"], [{"op": "add", "ssid": "Nine"}])
        self.assertNotIn("anneanne1", body.decode())         # the page never gets a password back
        self.assertEqual(post({"add": "Kafe", "pass": ""})[0], 200)   # an open network
        self.assertEqual(post({"cancel": "Kafe"})[0], 200)
        with self.store.lock:
            state = self.store.load()
            reply = WF.status(state, report)
            self.store.save(state)
        self.assertEqual(reply, {"wifi": [{"seq": 1, "add": "Nine", "pass": "anneanne1"}]})
        applied = {"wifi": {"nets": [{"ssid": "Nine"}, {"ssid": "Ev"}, {"ssid": "Okul", "fixed": True}], "on": "Ev", "seq": 1}}
        with self.store.lock:
            state = self.store.load()
            self.assertEqual(WF.status(state, applied), {})
            self.store.save(state)
        self.assertNotIn("anneanne1", json.dumps(self.store.load()))   # gone from this Mac once the toy has it
        d = get()
        self.assertEqual(([n["untested"] for n in d["nets"]], d["pending"]), ([True, False, False], []))
        for i in range(3):                                   # five saved at most: Nine, Ev and three more
            self.assertEqual(post({"add": f"Ag{i}", "pass": "12345678"})[0], 200)
        self.assertEqual(post({"add": "Fazla", "pass": "12345678"})[0], 400)
        self.assertEqual(post({"del": "Nine"})[0], 200)       # forgetting one makes room
        self.assertEqual(post({"add": "Fazla", "pass": "12345678"})[0], 200)
        self.assertEqual([p["op"] for p in get()["pending"]], ["add", "add", "add", "del", "add"])
        with self.store.lock:                                # a toy that had rebooted reports 0: all of it again
            state = self.store.load()
            self.assertEqual([o["seq"] for o in WF.status(state, {**applied, "wifi": {**applied["wifi"], "seq": 0}})["wifi"]],
                             [3, 4, 5, 6, 7])
            WF.status(state, {"wifi": {"nets": [{"ssid": "Nine"}], "on": "Nine", "seq": 7}})
            self.assertEqual(state["wifi"]["untested"], [])  # she is on it: it works
            state["wifi"]["ops"] = [{"add": "Eski", "pass": "12345678", "seq": 8, "at": int(time.time()) - WF.OP_TTL_S}]
            self.assertEqual(WF.status(state, {"wifi": {"nets": [], "on": "", "seq": 7}}), {})   # a week unseen: dropped
            self.assertEqual(WF.status(state, {"photo": 0}), {})   # an older toy: nothing
            for bad in ({"wifi": {"nets": "x", "seq": 0}}, {"wifi": {"nets": [], "seq": -1}}, {"wifi": {"nets": [1], "seq": 0}}):
                self.assertRaises(ValueError, WF.status, state, bad)

    def test_the_parents_own_routines(self):
        ck = self.paired()
        d = json.loads(self.req("GET", "/api/routines", cookie=ck)[2])
        self.assertEqual((d["routines"], d["busy"], d["max"]), ([None] * C.SLOTS, False, C.SLOTS))
        ok = {"text": "  Ödevini\tyaptın mı ", "when": "at", "at": "17:30", "days": "school"}
        st, _, body = self.req("POST", "/api/routines", {"slot": 2, "routine": ok}, cookie=ck)
        self.assertEqual(st, 200)
        r = json.loads(body)["routines"][2]
        self.assertEqual((r["text"], r["when"], r["at"], r["days"], r["ready"]), ("Ödevini yaptın mı?", "at", "17:30", "school", True))
        self.assertEqual(len(self.spoken), 20 + 3)  # the shared yes and no once, then her three ways of asking
        self.assertIn("Kuzu, Ödevini yaptın mı?", self.spoken)
        c = self.store.load()["custom"]
        data = (Path(self.tmp.name) / "custom.bin").read_bytes()
        self.assertEqual(data[:4], b"UCR1")
        ver, slots = struct.unpack_from("<HH", data, 4)
        self.assertEqual((ver, slots, c["built"]), (c["ver"], C.SLOTS, c["ver"]))
        table = [struct.unpack_from("<BBHHH", data, 8 + 8 * k) for k in range(C.SLOTS)]
        self.assertEqual(table[2], (4, 1, 17 * 60 + 30, c["slots"][2]["sver"], 0))
        self.assertTrue(all(t == (0, 0, 0, 0, 0) for k, t in enumerate(table) if k != 2))
        pk = data[C.HEAD:]
        self.assertEqual((pk[:4], *struct.unpack_from("<HH", pk, 4)), (b"UPO1", C.C_CLIPS, C.C_CLIPS))
        for i in [*range(20), *range(C.C_ASK + 20, C.C_ASK + 30)]:   # her yes and no, slot 3's ten asks
            off, n = struct.unpack_from("<II", pk, 8 + 8 * i)
            self.assertGreater(V.ogg_samples(pk[off:off + n]), 0, i)
        self.assertEqual(self.routines.file(ver), data)
        self.assertIsNone(self.routines.file(ver + 1))
        state = self.store.load()
        self.assertEqual(C.status(state, {"custom": 0}), {"routines": ver})   # a toy that takes them
        self.assertEqual(C.status(state, {"custom": ver}), {})
        self.assertEqual(C.status(state, {"photo": 0}), {})                   # older firmware: never offered
        n = len(self.spoken)
        self.assertEqual(self.req("POST", "/api/routines", {"slot": 2, "routine": ok}, cookie=ck)[0], 200)
        self.assertEqual(self.store.load()["custom"]["ver"], ver)             # the same: nothing new
        sver = c["slots"][2]["sver"]
        self.req("POST", "/api/routines", {"slot": 2, "routine": {**ok, "at": "18:00"}}, cookie=ck)
        c = self.store.load()["custom"]
        self.assertEqual((c["slots"][2]["sver"], len(self.spoken)), (sver, n))   # a new time: the same routine
        self.assertGreater(c["ver"], ver)
        for bad in ({"slot": 8, "routine": ok}, {"slot": "1", "routine": ok}, {"slot": 0, "routine": {**ok, "text": "a"}},
                    {"slot": 0, "routine": {**ok, "text": "x" * 81}}, {"slot": 0, "routine": {**ok, "when": "noon"}},
                    {"slot": 0, "routine": {**ok, "at": "25:00"}}, {"slot": 0, "routine": {**ok, "days": "mon"}},
                    {"slot": 0, "routine": [1]}, [1], {"slot": 0, "routine": {**ok, "text": 5}}):
            self.assertEqual(self.req("POST", "/api/routines", bad, cookie=ck)[0], 400, bad)
        self.mute = True                           # no voice to be had: saved, and it waits
        st, _, body = self.req("POST", "/api/routines", {"slot": 0, "routine": {"text": "Çantanı hazırladın mı?",
                                                                                "when": "pm", "days": "all"}}, cookie=ck)
        r = json.loads(body)["routines"]
        self.assertEqual((st, r[0]["ready"], r[2]["ready"]), (200, False, True))
        data = (Path(self.tmp.name) / "custom.bin").read_bytes()
        self.assertEqual(data[8], 0)               # not in the toy's table
        self.mute = False
        self.routines.retry()                      # (the listener starting again)
        self.assertTrue(json.loads(self.req("GET", "/api/routines", cookie=ck)[2])["routines"][0]["ready"])
        st, _, body = self.req("POST", "/api/routines", {"slot": 2, "routine": None}, cookie=ck)
        self.assertIsNone(json.loads(body)["routines"][2])
        self.assertEqual(C.clean("Dişler\x00 [whisper] <b>tamam mı\u200b"), "Dişler whisper btamam mı?")
        self.assertEqual(self.req("GET", "/api/routines")[0], 401)

    def test_hearts_on_the_photo_reach_the_senders_phone(self):
        from cryptography.hazmat.primitives.asymmetric import ec
        ck = self.paired()
        s = json.loads(self.req("GET", "/api/state", cookie=ck)[2])
        self.assertEqual(W.raw_public(self.vapid), W.unb64u(s["push_key"]))   # the page subscribes with it
        phone = ec.generate_private_key(ec.SECP256R1())  # the browser's keys
        auth = os.urandom(16)
        sub = {"endpoint": "https://fcm.googleapis.com/fcm/send/abc:123", "keys": {"p256dh": W.b64u(W.raw_public(phone)),
                                                                                  "auth": W.b64u(auth)}}
        for bad in ({**sub, "endpoint": "http://fcm.googleapis.com/x"}, {**sub, "endpoint": "https://evil.example/x"},
                    {**sub, "endpoint": "https://fcm.googleapis.com.evil.example/x"},
                    {**sub, "endpoint": "https://fcm.googleapis.com:8443/x"}, {**sub, "endpoint": "https://a@fcm.googleapis.com/x"},
                    {**sub, "keys": {**sub["keys"], "auth": "AAAA"}}, {**sub, "keys": {**sub["keys"], "p256dh": W.b64u(b"\x04" + b"\x01" * 64)}},
                    "x"):
            self.assertEqual(self.req("POST", "/api/push", {"subscription": bad}, cookie=ck)[0], 400, bad)
        self.assertEqual(self.req("POST", "/api/push", {"subscription": sub}, cookie=ck)[0], 200)
        W.check({**sub, "endpoint": "https://web.push.apple.com/QGx"})   # Apple's and Mozilla's too
        W.check({**sub, "endpoint": "https://updates.push.services.mozilla.com/wpush/v2/x"})
        F.voicebot.to_pack = lambda data, fmt="ogg", timeout=30: b"x"
        jpeg = V.ffmpeg(["-f", "lavfi", "-i", "color=c=pink:s=640x480", "-frames:v", "1", "-f", "image2", "-c:v", "mjpeg",
                         "pipe:1"], b"")
        st, _, body = self.req("POST", "/api/photo", jpeg, ctype="image/jpeg", cookie=ck)
        pid = json.loads(body)["id"]
        sent = []

        class Reply:
            status = 201
            def __enter__(self): return self
            def __exit__(self, *a): return False
        W._open = lambda req, timeout: sent.append(req) or Reply()
        news = []
        for n in (3, 3, 5, 2):                     # 3 taps, nothing new, 2 more, then a restart and 2 more
            state = self.store.load()
            news += F.photo_hearts(state, {"photo": pid, "photo_hearts": n}) or [None]
            self.store.save(state)
        self.assertEqual([x and x[1:] for x in news], [(3, pid), None, (5, pid), (7, pid)])
        self.assertEqual(F.photo_hearts(self.store.load(), {"photo": pid + 1, "photo_hearts": 9}), [])   # an unknown photo's
        state = self.store.load()                  # a toy with a gallery: each photo its own count
        F.push_kept(state["voice"], "photo", {"id": pid + 1, "by": state["voice"]["photo"]["by"]}, F.KEEP_PHOTOS)
        got = F.photo_hearts(state, {"photos": [{"id": pid + 1, "hearts": 4}, {"id": pid, "hearts": 3}]})
        self.assertEqual([x[1:] for x in got], [(4, pid + 1), (8, pid)])
        self.assertEqual(F.photo_hearts(state, {"photos": [{"id": pid + 1, "hearts": 4}]}), [])   # not reported: unknown, not 0
        self.assertEqual(F.photo_hearts(state, {"photos": [{"id": pid, "hearts": 3}]}), [])
        self.mac.RequestHandlerClass.fam.notify_hearts(news[-1], background=False)
        req = sent[-1]
        self.assertEqual((req.full_url, req.get_header("Content-encoding"), req.get_header("Ttl")),
                         (sub["endpoint"], "aes128gcm", "86400"))
        jwt = req.get_header("Authorization").split("t=")[1].split(",")[0]
        claims = json.loads(W.unb64u(jwt.split(".")[1]))
        self.assertEqual((claims["aud"], claims["sub"]), ("https://fcm.googleapis.com", "https://" + self.HOST))
        self.assertTrue(time.time() < claims["exp"] <= time.time() + 3600)
        from cryptography.hazmat.primitives import hashes
        from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature
        sig = W.unb64u(jwt.split(".")[2])
        self.vapid.public_key().verify(encode_dss_signature(int.from_bytes(sig[:32], "big"), int.from_bytes(sig[32:], "big")),
                                       ".".join(jwt.split(".")[:2]).encode(), ec.ECDSA(hashes.SHA256()))
        self.assertEqual(json.loads(decrypt(req.data, phone, auth)),   # what the phone shows
                         {"title": "🦄 Unicorn", "body": "Fotoğrafınıza 7 kalp geldi ❤️", "tag": f"photo-{pid}"})
        self.assertEqual(json.loads(self.req("GET", "/api/state", cookie=ck)[2])["photo_hearts"], 7)
        Reply.status = 410                          # the phone unsubscribed: forgotten
        W._open = lambda req, timeout: (_ for _ in ()).throw(urllib.error.HTTPError(req.full_url, 410, "Gone", {}, io.BytesIO()))
        self.mac.RequestHandlerClass.fam.notify_hearts(news[-1], background=False)
        self.assertIsNone(self.store.load()["family"]["devices"][0]["push"])

    def test_chunked_bodies_as_a_tunnel_may_send_them(self):
        ck = self.paired()
        c = http.client.HTTPConnection("127.0.0.1", self.srv.server_address[1], timeout=10)
        c.request("POST", "/api/heart", body=iter([b'{"n":', b' 2}']), encode_chunked=True,
                  headers={"Origin": "https://" + self.HOST, "Cookie": ck, "Content-Type": "application/json",
                           "Transfer-Encoding": "chunked"})
        r = c.getresponse()
        self.assertEqual((r.status, json.loads(r.read())["hearts"]), (200, 2))
        c.close()

    def test_too_big_bodies_are_refused_unread(self):
        ck = self.paired()
        for cookie, want in ((None, 401), ("__Host-dev=forged", 401), (ck, 413)):
            c = http.client.HTTPConnection("127.0.0.1", self.srv.server_address[1], timeout=10)
            c.putrequest("POST", "/api/voice")
            for k, v in (("Origin", "https://" + self.HOST), ("Content-Type", "audio/webm"),
                         ("Content-Length", str(FF.VOICE_MAX + 1))) + ((("Cookie", cookie),) if cookie else ()):
                c.putheader(k, v)
            c.endheaders()
            self.assertEqual(c.getresponse().status, want)
            c.close()

    def test_rate_limit(self):
        ck = self.paired()
        codes = [self.req("POST", "/api/heart", {"n": 1}, cookie=ck)[0] for _ in range(FF.RATE_N + 1)]
        self.assertEqual(codes[-1], 429)
        self.assertEqual(codes.count(200), FF.RATE_N)

    def test_the_mac_asleep(self):
        ck = self.paired()
        FF.Handler.front.mac = "http://127.0.0.1:9"   # nothing listens there
        st, _, body = self.req("POST", "/api/heart", {"n": 1}, cookie=ck)
        self.assertEqual((st, json.loads(body)["error"]), (503, "mac"))

    def test_the_kept_voices_and_photos_on_the_page(self):
        mum, dad = self.paired("Anne"), self.paired("Baba")
        clip = V.ffmpeg(["-f", "lavfi", "-i", "sine=f=440:r=16000", "-t", "0.3", "-ac", "1", *V.OPUS, "pipe:1"], b"")
        F.voicebot.to_pack = lambda data, fmt: V.pack([clip], 1)
        mid = json.loads(self.req("POST", "/api/voice", b"WEBM", ctype="audio/webm", cookie=mum)[2])["id"]
        fam = self.mac.RequestHandlerClass.fam
        h = {d["label"]: d["h"] for d in self.store.load()["family"]["devices"]}
        pid = fam.keep_photo(b"\x1f\x00" * (F.PHOTO_BYTES // 2), h["Anne"])   # all blue
        raw = self.req("GET", "/api/state", cookie=dad)[2]
        s = json.loads(raw)
        self.assertEqual([(m["id"], m["by"], m["heard"]) for m in s["messages"]], [(mid, "Anne", False)])
        self.assertEqual([(p["id"], p["by"], p["seen"], p["hearts"]) for p in s["photos"]], [(pid, "Anne", False, 0)])
        self.assertNotIn(h["Anne"].encode(), raw)
        for op, i, magic in (("voice", mid, (b"ID3", b"\xff")), ("photo", pid, b"\xff\xd8\xff")):
            st, _, body = self.req("GET", f"/api/{op}?id={i}", cookie=dad)
            self.assertEqual((st, body.startswith(magic)), (200, True), op)
            self.assertEqual(self.req("GET", f"/api/{op}?id={i}")[0], 401)
            self.assertEqual(self.req("GET", f"/api/{op}?id={i}", cookie=FF.COOKIE + "=nope")[0], 401)
            self.assertEqual(self.req("GET", f"/api/{op}?id={i % 0x7FFF + 1}", cookie=dad)[0], 404)
            for bad in ("", "?id=", "?id=x", "?id=../1", f"?id={i}&id=2", "?id=123456"):
                self.assertEqual(self.req("GET", f"/api/{op}{bad}", cookie=dad)[0], 400, bad)
        rgb = V.ffmpeg(["-f", "mjpeg", "-i", "pipe:0", "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1"], body)
        self.assertEqual(len(rgb), F.PHOTO_W * F.PHOTO_H * 3)
        self.assertTrue(rgb[0] < 40 and rgb[1] < 40 and rgb[2] > 215)      # blue stays blue
        broken = fam.keep_photo(b"short")
        self.assertEqual(self.req("GET", f"/api/photo?id={broken}", cookie=dad)[0], 422)
        F.forget(self.store, h["Anne"])                                      # its photos stay, without a name
        self.assertEqual(json.loads(self.req("GET", "/api/state", cookie=dad)[2])["photos"][1]["by"], "")
        self.assertEqual(self.req("GET", f"/api/photo?id={pid}", cookie=mum)[0], 401)

    def test_photo_to_the_toy(self):
        import subprocess
        def jpeg(size):
            return subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                                   f"testsrc=size={size}", "-frames:v", "1", "-f", "mjpeg", "pipe:1"],
                                  capture_output=True, check=True).stdout
        ck = self.paired()
        self.assertEqual(self.req("POST", "/api/photo", b"\x89PNG", ctype="image/jpeg", cookie=ck)[0], 422)
        self.assertEqual(self.req("POST", "/api/photo", jpeg("2000x1200"), ctype="image/jpeg", cookie=ck)[0], 422)   # too many pixels
        st, _, body = self.req("POST", "/api/photo", jpeg("640x480"), ctype="image/jpeg", cookie=ck)
        self.assertEqual(st, 200)
        pid = json.loads(body)["id"]
        state = self.store.load()
        self.assertEqual(F.photo_status(state, {"photo": 0, "photo_seen": 0}), {"photo": pid})
        raw = F.photo_file(state, pid, Path(self.tmp.name) / "messages")
        self.assertEqual(len(raw), F.PHOTO_BYTES)
        self.assertIsNone(F.photo_file(state, pid + 1, Path(self.tmp.name) / "messages"))
        self.assertEqual(F.photo_status(state, {"photo": pid, "photo_seen": 0}), {})   # it holds it: not again
        F.photo_status(state, {"photo": pid, "photo_seen": pid})
        self.assertTrue(state["voice"]["photo"]["seen"])
        self.store.save(state)
        self.assertEqual(json.loads(self.req("GET", "/api/state", cookie=ck)[2])["photo"], "görüldü")
        st, _, body = self.req("POST", "/api/photo", jpeg("368x448"), ctype="image/jpeg", cookie=ck)
        new = json.loads(body)["id"]
        state = self.store.load()
        self.assertEqual(F.photo_status(state, {"photos": []}), {"photos": [{"id": pid, "seen": True}, {"id": new, "seen": False}]})
        self.assertEqual(F.photo_status(state, {"photos": [{"id": pid, "seen": True}, {"id": new, "seen": True}]}), {})
        self.assertTrue(state["voice"]["photo"]["seen"])
        fam = self.mac.RequestHandlerClass.fam
        ids = [fam.keep_photo(b"%d" % i) for i in range(F.KEEP_PHOTOS)]   # nine more: the first two fall off
        files = {p.name for p in (Path(self.tmp.name) / "messages").glob("photo-*")}
        self.assertEqual(files, {f"photo-{i}.rgb" for i in ids})
        self.assertEqual([p["id"] for p in F.photo_status(self.store.load(), {"photos": []})["photos"]], ids)

if __name__ == "__main__":
    unittest.main()
