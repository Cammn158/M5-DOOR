#!/usr/bin/env bash
set -euo pipefail

# Flash AtomS3R-Cam directly from Intel NUC over its existing USB-C cable
# using the bundled esptool inside the door-hub Docker image (preserves NVS face DB).
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HUB_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
PORT="${1:-}"

cd "${HUB_DIR}"

echo "=== [1/3] Dừng tạm container aclab-door-hub để nhả cổng USB ==="
docker compose stop door-hub || true

echo "=== [2/3] Nạp firmware AtomS3R-Cam v2.1 (Face + Echo Audio) từ image (giữ nguyên NVS) ==="
if [ -n "${PORT}" ]; then
  docker compose run --rm --no-deps door-hub flash-atom "${PORT}"
else
  docker compose run --rm --no-deps door-hub flash-atom
fi

echo "=== [3/3] Khởi động lại aclab-door-hub ==="
docker compose up -d door-hub
echo "Hoàn tất! Kiểm tra trạng thái: curl -s http://127.0.0.1:8080/api/status"
