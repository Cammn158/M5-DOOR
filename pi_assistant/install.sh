#!/usr/bin/env bash
# Install or update the assistant on a Raspberry Pi. Run as the normal user: ./install.sh
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
[ "$(id -u)" -ne 0 ] || { echo "Run as your normal user, not root (sudo is used where needed)."; exit 1; }

sudo apt-get update -qq
sudo apt-get install -y -qq alsa-utils ffmpeg libopus0 python3-venv
sudo usermod -aG audio,dialout "$USER"

python3 -m venv .venv
.venv/bin/pip install -q -U -r requirements.txt

sudo tee /etc/systemd/system/xiaozhi-assistant.service >/dev/null <<UNIT
[Unit]
Description=Xiaozhi voice assistant
Wants=network-online.target
After=network-online.target sound.target

[Service]
User=$USER
SupplementaryGroups=audio dialout
WorkingDirectory=$PWD
ExecStart=$PWD/.venv/bin/python -u -m assistant
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
UNIT

# YouTube changes often and then refuses an old yt-dlp, so that one is updated every week.
sudo tee /etc/systemd/system/xiaozhi-assistant-update.service >/dev/null <<UNIT
[Unit]
Description=Update yt-dlp for the Xiaozhi voice assistant
Wants=network-online.target
After=network-online.target

[Service]
Type=oneshot
User=$USER
WorkingDirectory=$PWD
ExecStart=$PWD/.venv/bin/pip install -q -U yt-dlp[default] deno
UNIT
sudo tee /etc/systemd/system/xiaozhi-assistant-update.timer >/dev/null <<UNIT
[Unit]
Description=Weekly yt-dlp update

[Timer]
OnCalendar=Mon 04:00
RandomizedDelaySec=1h
Persistent=true

[Install]
WantedBy=timers.target
UNIT
sudo systemctl daemon-reload
sudo systemctl enable -q --now xiaozhi-assistant-update.timer
sudo systemctl enable -q xiaozhi-assistant
sudo systemctl restart xiaozhi-assistant
echo "Done. Logs: journalctl -u xiaozhi-assistant -f"
