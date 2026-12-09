"""The family page on the internet: a Cloudflare Tunnel to the home server's front (server/family_front.py).

    CF_API_TOKEN=... python3 server/tunnel.py <hostname>        e.g. unicorn.example.com

Run on the Mac; the tunnel's connector runs on the home server (server/deploy-family.sh installs it). The API
token needs Account > Cloudflare Tunnel > Edit and Zone > DNS > Edit for the hostname's zone; it is read from the
environment and never printed or stored. Each step is skipped when already so:
  1. a remotely-managed tunnel "unicorn-pet" in the zone's account (only that tunnel's routes are ever written);
  2. its only route: <hostname> -> http://127.0.0.1:8767 on the home server, everything else 404;
  3. a proxied CNAME <hostname> -> <tunnel>.cfargotunnel.com (an existing record of another kind: refused);
  4. the tunnel's run token in ~/.config/unicorn-pet/tunnel.token (mode 600), for deploy-family.sh to copy;
  5. personal.json "family": host, and a random key the front shares with the listener (restart the listener).
"""
import json
import os
import secrets
import sys
import urllib.error
import urllib.request
from pathlib import Path

API = "https://api.cloudflare.com/client/v4"
NAME = "unicorn-pet"
CONF = Path.home() / ".config" / "unicorn-pet"
TOKEN_FILE = CONF / "tunnel.token"
PERSONAL = CONF / "personal.json"


def cf(method, path, body=None):
    req = urllib.request.Request(API + path, method=method, data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Authorization": "Bearer " + os.environ["CF_API_TOKEN"],
                                          "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            out = json.load(r)
    except urllib.error.HTTPError as e:    # the API's own words (never the token: it is only in the header)
        out = json.load(e) if e.headers.get_content_type() == "application/json" else {"errors": [{"message": e.reason}]}
    if not out.get("success"):
        sys.exit(f"{method} {path.split('?')[0]}: {[x.get('message') for x in out.get('errors', [])]}")
    return out["result"]


def write_private(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path.with_suffix(".tmp"), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(data)
    os.replace(path.with_suffix(".tmp"), path)


def main():
    if len(sys.argv) != 2 or "." not in sys.argv[1] or not os.environ.get("CF_API_TOKEN"):
        sys.exit(__doc__)
    host = sys.argv[1].lower().strip(".")
    personal = json.loads(PERSONAL.read_text())
    port = 8767                            # the front's, on the home server

    zone = next((z for z in cf("GET", "/zones?per_page=50") if host == z["name"] or host.endswith("." + z["name"])), None)
    if not zone:
        sys.exit(f"no zone for {host} under this token")
    acc = zone["account"]["id"]

    tun = cf("GET", f"/accounts/{acc}/cfd_tunnel?name={NAME}&is_deleted=false")
    tun = tun[0] if tun else cf("POST", f"/accounts/{acc}/cfd_tunnel", {"name": NAME, "config_src": "cloudflare"})
    print(f"tunnel {NAME}: {tun['id']}")

    cf("PUT", f"/accounts/{acc}/cfd_tunnel/{tun['id']}/configurations", {"config": {"ingress": [
        {"hostname": host, "service": f"http://127.0.0.1:{port}", "originRequest": {}},
        {"service": "http_status:404"}]}})
    print(f"route: {host} -> 127.0.0.1:{port}")

    target = f"{tun['id']}.cfargotunnel.com"
    rec = cf("GET", f"/zones/{zone['id']}/dns_records?name={host}")
    want = {"type": "CNAME", "name": host, "content": target, "proxied": True, "comment": "unicorn-pet family page"}
    if not rec:
        cf("POST", f"/zones/{zone['id']}/dns_records", want)
    elif rec[0]["type"] != "CNAME" or rec[0]["content"] != target:
        sys.exit(f"{host} already has a {rec[0]['type']} record elsewhere: not touched")
    else:
        pass                               # already ours
    print(f"dns: {host} CNAME (proxied)")

    write_private(TOKEN_FILE, cf("GET", f"/accounts/{acc}/cfd_tunnel/{tun['id']}/token"))
    print(f"run token: {TOKEN_FILE} (600)")

    fam = personal.get("family") or {}
    if fam.get("host") != host or not fam.get("key"):
        personal["family"] = {**fam, "host": host, "key": fam.get("key") or secrets.token_urlsafe(32)}
        write_private(PERSONAL, json.dumps(personal, indent=2, ensure_ascii=False))
        print("personal.json: family host and key set; restart the listener")


if __name__ == "__main__":
    main()
