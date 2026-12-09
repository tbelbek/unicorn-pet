#!/bin/sh
# The family page's front and its tunnel connector onto the home server (Linux, systemd user services; the Mac
# is never opened to the web). Run on the Mac after server/tunnel.py:
#     server/deploy-family.sh <ssh target> <the listener as the home server reaches it>
#     e.g. server/deploy-family.sh me@homeserver http://100.64.0.2:8765
# Copies family_front.py + family_web/ to ~/unicorn-family, writes ~/.config/unicorn-pet/family.json (host, the
# listener's URL, the shared key) and tunnel.token there with mode 600 (through ssh's stdin: never on a command
# line), installs unicorn-family.service + unicorn-tunnel.service and (re)starts them. Again any time: idempotent.
set -eu
[ $# -eq 2 ] || { sed -n '2,8p' "$0"; exit 2; }
target=$1 mac=$2
here=$(cd "$(dirname "$0")" && pwd)
conf=$HOME/.config/unicorn-pet
[ -s "$conf/tunnel.token" ] || { echo "no $conf/tunnel.token: run server/tunnel.py first" >&2; exit 1; }

ssh "$target" 'mkdir -p ~/unicorn-family/family_web ~/.config/unicorn-pet ~/.config/systemd/user && chmod 700 ~/.config/unicorn-pet'
scp -q "$here/family_front.py" "$target:unicorn-family/"
scp -q "$here"/family_web/* "$target:unicorn-family/family_web/"

python3 - "$conf/personal.json" "$mac" <<'EOF' | ssh "$target" 'umask 077; cat > ~/.config/unicorn-pet/family.json'
import json, sys
fam = json.load(open(sys.argv[1]))["family"]
print(json.dumps({"host": fam["host"], "key": fam["key"], "mac": sys.argv[2], "port": 8767}))
EOF
ssh "$target" 'umask 077; cat > ~/.config/unicorn-pet/tunnel.token' < "$conf/tunnel.token"

ssh "$target" 'cat > ~/.config/systemd/user/unicorn-family.service' <<'EOF'
[Unit]
Description=Unicorn Pet family page (front)
After=network-online.target

[Service]
ExecStart=/usr/bin/python3 %h/unicorn-family/family_front.py
Restart=always
RestartSec=5
NoNewPrivileges=yes

[Install]
WantedBy=default.target
EOF
ssh "$target" 'cat > ~/.config/systemd/user/unicorn-tunnel.service' <<'EOF'
[Unit]
Description=Unicorn Pet family page (Cloudflare Tunnel)
After=network-online.target unicorn-family.service

[Service]
ExecStart=/usr/bin/env cloudflared tunnel --no-autoupdate run --token-file %h/.config/unicorn-pet/tunnel.token
Restart=always
RestartSec=10
NoNewPrivileges=yes

[Install]
WantedBy=default.target
EOF
ssh "$target" 'systemctl --user daemon-reload && systemctl --user enable -q unicorn-family unicorn-tunnel &&
               systemctl --user restart unicorn-family unicorn-tunnel && sleep 3 &&
               systemctl --user is-active unicorn-family unicorn-tunnel'
