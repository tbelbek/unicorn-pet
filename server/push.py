"""Web Push to the family page's phones, sent from the Mac (RFC 8030 delivery, RFC 8291 aes128gcm encryption,
RFC 8292 VAPID), with the `cryptography` package. The phone subscribes on the page (sw.js); its push service
(Google, Apple, Mozilla, Microsoft) hands the message to it, end to end encrypted with the phone's keys.

The VAPID key pair is made once, in KEY_FILE (mode 600); its public half goes to the page for subscribing.
Only endpoints on the push services below are ever contacted, and redirects are not followed.
"""
import base64
import hashlib
import hmac
import json
import os
import struct
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

KEY_FILE = Path.home() / ".config/unicorn-pet/vapid.pem"
HOSTS = ("fcm.googleapis.com", "updates.push.services.mozilla.com")   # exactly these, and any host under:
HOST_SUFFIXES = (".push.apple.com", ".notify.windows.com", ".push.services.mozilla.com")
RS = 4096


def b64u(b):
    return base64.urlsafe_b64encode(b).rstrip(b"=").decode()


def unb64u(s):
    if not isinstance(s, str) or len(s) > 400:
        raise ValueError("base64")
    return base64.urlsafe_b64decode(s + "=" * (-len(s) % 4))


def _ec():
    from cryptography.hazmat.primitives.asymmetric import ec
    return ec


def load_key(path=KEY_FILE):
    """The VAPID private key, made on first use."""
    from cryptography.hazmat.primitives import serialization
    path = Path(path)
    if path.exists():
        return serialization.load_pem_private_key(path.read_bytes(), None)
    key = _ec().generate_private_key(_ec().SECP256R1())
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                  serialization.NoEncryption()))
    return key


def raw_public(key):
    from cryptography.hazmat.primitives import serialization
    return key.public_key().public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)


def check(sub):
    """A subscription from the page (PushSubscription.toJSON()): {"endpoint", "p256dh", "auth"}, or ValueError."""
    if not isinstance(sub, dict):
        raise ValueError("subscription")
    ep, keys = sub.get("endpoint"), sub.get("keys") or {}
    if not isinstance(ep, str) or len(ep) > 1000:
        raise ValueError("endpoint")
    u = urllib.parse.urlsplit(ep)
    host = (u.hostname or "").lower()
    if u.scheme != "https" or u.port not in (None, 443) or u.username or u.password or \
            not (host in HOSTS or host.endswith(HOST_SUFFIXES)):
        raise ValueError("endpoint")
    p256dh, auth = unb64u(keys.get("p256dh")), unb64u(keys.get("auth"))
    if len(p256dh) != 65 or p256dh[0] != 4 or len(auth) != 16:
        raise ValueError("keys")
    _ec().EllipticCurvePublicKey.from_encoded_point(_ec().SECP256R1(), p256dh)   # a point on the curve
    return {"endpoint": ep, "p256dh": b64u(p256dh), "auth": b64u(auth)}


def _hmac(key, data):
    return hmac.new(key, data, hashlib.sha256).digest()


def encrypt(plain, p256dh, auth, salt=None, eph=None):
    """RFC 8291: one aes128gcm record for the phone's keys (salt and eph only for the RFC's test vector)."""
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    ec = _ec()
    eph = eph or ec.generate_private_key(ec.SECP256R1())
    salt = salt or os.urandom(16)
    ua = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), p256dh)
    shared = eph.exchange(ec.ECDH(), ua)
    as_pub = raw_public(eph)
    ikm = _hmac(_hmac(auth, shared), b"WebPush: info\x00" + p256dh + as_pub + b"\x01")
    prk = _hmac(salt, ikm)
    cek = _hmac(prk, b"Content-Encoding: aes128gcm\x00\x01")[:16]
    nonce = _hmac(prk, b"Content-Encoding: nonce\x00\x01")[:12]
    if len(plain) + 1 + 16 > RS:
        raise ValueError("too long")
    return salt + struct.pack(">IB", RS, len(as_pub)) + as_pub + AESGCM(cek).encrypt(nonce, plain + b"\x02", None)


def vapid(key, endpoint, sub, now=None):
    """The Authorization header: an ES256 JWT for the push service's origin, good for under an hour."""
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature
    u = urllib.parse.urlsplit(endpoint)
    head = b64u(json.dumps({"typ": "JWT", "alg": "ES256"}, separators=(",", ":")).encode())
    claims = b64u(json.dumps({"aud": f"{u.scheme}://{u.netloc}", "exp": int(now or time.time()) + 3000, "sub": sub},
                             separators=(",", ":")).encode())
    r, s = decode_dss_signature(key.sign(f"{head}.{claims}".encode(), _ec().ECDSA(hashes.SHA256())))
    jwt = f"{head}.{claims}.{b64u(r.to_bytes(32, 'big') + s.to_bytes(32, 'big'))}"
    return f"vapid t={jwt}, k={b64u(raw_public(key))}"


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *a, **k):
        return None


_open = urllib.request.build_opener(_NoRedirect).open


def send(key, sub, message, sub_claim, topic="", ttl=86400, opener=None):
    """POST one message (a dict, as JSON) to a checked subscription. The push service's status: 201 delivered
    (queued), 404/410 gone (forget it), anything else a failure. Network errors are -1."""
    s = check({"endpoint": sub["endpoint"], "keys": {"p256dh": sub["p256dh"], "auth": sub["auth"]}})
    body = encrypt(json.dumps(message, ensure_ascii=False).encode(), unb64u(s["p256dh"]), unb64u(s["auth"]))
    headers = {"TTL": str(ttl), "Content-Encoding": "aes128gcm", "Content-Type": "application/octet-stream",
               "Urgency": "normal", "Authorization": vapid(key, s["endpoint"], sub_claim)}
    if topic:
        headers["Topic"] = topic[:32]
    req = urllib.request.Request(s["endpoint"], data=body, headers=headers, method="POST")
    try:
        with (opener or _open)(req, timeout=15) as r:
            return r.status
    except urllib.error.HTTPError as e:
        with e:                            # the service's reason (Apple: {"reason": ...}) into the log; no secrets
            why = e.read(200).decode(errors="replace").replace("\n", " ")
        print(f"push: {urllib.parse.urlsplit(s['endpoint']).netloc} {e.code} {why}", file=sys.stderr, flush=True)
        return e.code
    except OSError:
        return -1
