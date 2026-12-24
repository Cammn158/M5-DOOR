#!/bin/sh
set -eu

CMD="${1:-serve}"

if [ "${CMD}" = "serve" ]; then
  exec uvicorn app:app --host "${DOOR_HUB_HOST:-0.0.0.0}" --port "${DOOR_HUB_PORT:-8080}"
fi

if [ "${CMD}" = "flash-atom" ]; then
  PORT="${2:-}"
  if [ -z "${PORT}" ]; then
    PORT="$(python - <<'PY'
import glob
from serial.tools import list_ports

chosen = ""
for p in list_ports.comports():
    if p.vid == 0x303A:
        chosen = p.device
        break
if not chosen:
    acms = sorted(glob.glob("/dev/ttyACM*"))
    if acms:
        chosen = acms[0]
print(chosen)
PY
)"
  fi

  if [ -z "${PORT}" ] || [ ! -e "${PORT}" ]; then
    echo "ERROR: Không tìm thấy cổng USB-C của AtomS3R-Cam (/dev/ttyACM*)." >&2
    echo "Gợi ý: Kiểm tra cáp USB-C cắm vào NUC hoặc chỉ định cổng: flash-atom /dev/ttyACM0" >&2
    exit 1
  fi

  echo "=== Nạp firmware AtomS3R-Cam v2.1 (Face + Atomic Echo Base Audio) qua ${PORT} (giữ nguyên NVS) ==="
  exec python -m esptool \
    --chip esp32s3 \
    --port "${PORT}" \
    --baud "${ATOM_FLASH_BAUD:-460800}" \
    --before default_reset \
    --after hard_reset \
    write_flash -z \
    --flash_mode dio \
    --flash_freq 80m \
    --flash_size 8MB \
    0x0 /app/firmware/atoms3r_cam/bootloader.bin \
    0x8000 /app/firmware/atoms3r_cam/partitions.bin \
    0x50000 /app/firmware/atoms3r_cam/firmware.bin
fi

exec "$@"
