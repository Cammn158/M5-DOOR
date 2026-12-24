#!/usr/bin/env bash
set -euo pipefail

# Setup ACLAB NUC Door Hub + Tailscale Funnel on Linux NUC
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HUB_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
PORT="${DOOR_HUB_PORT:-8080}"

echo "=== [1/4] Creating Python venv & installing dependencies ==="
python3 -m venv "${HUB_DIR}/.venv"
"${HUB_DIR}/.venv/bin/pip" install --upgrade pip
"${HUB_DIR}/.venv/bin/pip" install -r "${HUB_DIR}/requirements.txt"

echo "=== [2/4] Ensuring current user has serial (dialout) permission ==="
if ! id -nG "$USER" | grep -qw dialout; then
  echo "Adding $USER to dialout group (re-login or reboot may be required)..."
  sudo usermod -aG dialout "$USER" || true
fi

echo "=== [3/4] Installing systemd service (aclab-door-hub.service) ==="
SERVICE_FILE="/etc/systemd/system/aclab-door-hub.service"
sudo tee "${SERVICE_FILE}" >/dev/null <<EOF
[Unit]
Description=ACLAB NUC Smart Door Hub (AtomS3R-Cam USB + M5 Sync + Funnel)
After=network-online.target tailscaled.service
Wants=network-online.target

[Service]
Type=simple
User=${USER}
WorkingDirectory=${HUB_DIR}
Environment=DOOR_HUB_HOST=0.0.0.0
Environment=DOOR_HUB_PORT=${PORT}
Environment=ATOM_PORT=auto
ExecStart=${HUB_DIR}/.venv/bin/uvicorn app:app --host 0.0.0.0 --port ${PORT}
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl daemon-reload
sudo systemctl enable --now aclab-door-hub.service

echo "=== [4/4] Enabling Tailscale Funnel on port ${PORT} ==="
if command -v tailscale >/dev/null 2>&1; then
  sudo tailscale funnel --bg "${PORT}"
  echo ""
  echo "Tailscale Funnel active! Check public HTTPS URL with:"
  tailscale funnel status
else
  echo "WARNING: tailscale CLI not found. Install Tailscale and run: sudo tailscale funnel --bg ${PORT}"
fi
