"""The toy's WiFi networks from the family page: see them, add one, forget one.

The toy reports its list with every /v1/status ("wifi": {"nets": [{"ssid", "fixed"}], "on": ssid, "seq": n}); the
page's changes wait here as numbered ops (state.json "wifi") and ride the status reply until the toy reports it has
applied them (its seq), then they are dropped - a password stays on this Mac only until the toy has it. The toy
applies them in order; adding is "add or replace", forgetting an absent one is nothing, so a resend is harmless.

An op the toy has not picked up in a week (it has not been home) is dropped, password and all; the page can also
take one back before then. A network added from here was never joined, so it shows "untested" until the toy reports
being on it (a typo would only show at the place it is for).

Two refusals keep the toy from being stranded away from this Mac, since only the toy itself can fix that: the
network it is on now cannot be forgotten or given a new password from here, and nothing changes before the toy has
reported a list at all (an older firmware never does). The toy checks the first one again itself.
"""
import time

SAVED_MAX = 5                              # WIFI_SAVED_MAX (core/unicorn.h)
OPS_MAX = 6                                # pending at once, and what one reply carries (the toy reads 4 KB)
OP_TTL_S = 7 * 86400


def _ssid(s):
    if not isinstance(s, str) or not 1 <= len(s.encode()) <= 32 or any(ord(c) < 0x20 or ord(c) == 0x7F for c in s):
        raise ValueError("Ağ adı 1-32 karakter olmalı.")
    return s


def _password(p):
    if p is None or p == "":
        return ""
    ok = isinstance(p, str) and p.isascii() and (8 <= len(p) <= 63 and p.isprintable() or
                                                 len(p) == 64 and all(c in "0123456789abcdefABCDEF" for c in p))
    if not ok:
        raise ValueError("Şifre 8-63 karakter olmalı (açık ağda boş).")
    return p


def view(state):
    """What the page shows: the toy's list as last reported, and what is still on its way (never a password)."""
    w = state.get("wifi") or {}
    _expire(w)
    toy = w.get("toy")
    untested = set(w.get("untested", []))
    return {"known": toy is not None,
            "nets": [{**n, "untested": n["ssid"] in untested} for n in toy["nets"]] if toy else [],
            "on": toy.get("on", "") if toy else "",
            "seen": toy.get("at") if toy else None,
            "pending": [{"op": "add" if "add" in o else "del", "ssid": o.get("add", o.get("del"))} for o in w.get("ops", [])],
            "max": SAVED_MAX}


def _expire(w, now=None):
    now = now or time.time()
    w["ops"] = [o for o in w.get("ops", []) if now - o.get("at", now) < OP_TTL_S]


def change(state, req):
    """{"add": ssid, "pass": p}, {"del": ssid} or {"cancel": ssid} (take back what still waits): queued for the
    toy. ValueError (the page shows it) when refused."""
    w = state.setdefault("wifi", {})
    _expire(w)
    toy = w.get("toy")
    if not toy:
        raise ValueError("Oyuncak ağlarını henüz bildirmedi; bir sonraki bağlanışını bekleyin.")
    if not isinstance(req, dict) or sum(k in req for k in ("add", "del", "cancel")) != 1:
        raise ValueError("json")
    ssid = _ssid(req.get("add", req.get("del", req.get("cancel"))))
    if "cancel" in req:
        w["ops"] = [o for o in w["ops"] if o.get("add", o.get("del")) != ssid]
        return
    if ssid == toy.get("on"):
        raise ValueError("Oyuncak şu an bu ağa bağlı; bunu oyuncağın kendi ayarlarından değiştirin.")
    ops = [o for o in w.get("ops", []) if o.get("add", o.get("del")) != ssid]   # the newest word on a network wins
    saved = [n["ssid"] for n in toy["nets"] if not n.get("fixed")]
    if "del" in req:
        if any(n["ssid"] == ssid and n.get("fixed") for n in toy["nets"]):
            raise ValueError("Bu ağ oyuncağa gömülü; buradan silinemez.")
        if ssid in saved:
            ops.append({"del": ssid})
    else:
        password = _password(req.get("pass"))
        will = set(saved)
        for o in ops:
            (will.add if "add" in o else will.discard)(o.get("add", o.get("del")))
        if ssid not in will and len(will) >= SAVED_MAX:
            raise ValueError(f"Oyuncakta en çok {SAVED_MAX} ağ kayıtlı olabilir; önce birini silin.")
        ops.append({"add": ssid, "pass": password})
        if ssid not in w.setdefault("untested", []):
            w["untested"].append(ssid)
    if len(ops) > OPS_MAX:
        raise ValueError("Önceki değişiklikler oyuncağa ulaşınca tekrar deneyin.")
    seq = max(w.get("seq", 0), toy.get("seq", 0))   # never at or under what the toy says it has: it would skip it
    for o in ops:
        if "seq" not in o:
            seq += 1
            o["seq"], o["at"] = seq, int(time.time())
    w["seq"], w["ops"] = seq, ops


def status(state, report):
    """Inside /v1/status (store lock held): keep the toy's list, drop what it has applied, send what it has not."""
    r = report.get("wifi")
    if not isinstance(r, dict):
        return {}
    nets = r.get("nets")
    done = r.get("seq")
    if not isinstance(nets, list) or type(done) is not int or done < 0:
        raise ValueError("wifi")
    clean = []
    for n in nets[:16]:
        if not isinstance(n, dict) or not isinstance(n.get("ssid"), str):
            raise ValueError("wifi")
        clean.append({"ssid": n["ssid"][:64], "fixed": n.get("fixed") is True})
    on = r.get("on") if isinstance(r.get("on"), str) else ""
    w = state.setdefault("wifi", {})
    w["toy"] = {"nets": clean, "on": on[:64], "seq": done, "at": int(time.time())}
    _expire(w)
    w["ops"] = [o for o in w["ops"] if o["seq"] > done]
    names = {n["ssid"] for n in clean}     # untested until she is on it; forgotten ones drop out
    w["untested"] = [s for s in w.get("untested", []) if s != on[:64] and
                     (s in names or any(o.get("add") == s for o in w["ops"]))]
    if not w["ops"]:
        return {}
    return {"wifi": [{"seq": o["seq"], **({"add": o["add"], "pass": o["pass"]} if "add" in o else {"del": o["del"]})}
                     for o in w["ops"][:OPS_MAX]]}
