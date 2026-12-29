"""Packs the web pages and the wake words, then flashes the Core2.

Usage: python core2_panel/scripts/flash.py [--port COM12] [--env core2-panel] [--first] [--app-only]
--first     also clears what an older firmware left in the areas of the settings and the reminders
--app-only  only the program
Build first: pio run -e core2-panel
"""
import argparse
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
PANEL = HERE.parent / "waveshare_4b"
PIO = Path.home() / ".platformio"
PYTHON = PIO / "penv/Scripts/python.exe"
ESPTOOL = PIO / "packages/tool-esptoolpy/esptool.py"


def run(*args):
    print(">", *[str(a) for a in args], flush=True)
    subprocess.run([str(a) for a in args], check=True, env={**os.environ, "PYTHONUTF8": "1"})


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--port", default="COM12")
    p.add_argument("--env", default="core2-panel")
    p.add_argument("--first", action="store_true")
    p.add_argument("--app-only", action="store_true")
    a = p.parse_args()
    build = HERE / ".pio/build" / a.env
    if not (build / "firmware.bin").exists():
        sys.exit(f"No firmware in {build}: run pio run -e {a.env} first")

    images = [("0x1000", build / "bootloader.bin"), ("0x8000", build / "partitions.bin"),
              ("0xe000", build / "ota_data_initial.bin"), ("0x20000", build / "firmware.bin")]
    if not a.app_only:
        run(PYTHON, PANEL / "scripts/build_web_fs.py")
        sr = HERE / "managed_components/espressif__esp-sr"
        run(PYTHON, sr / "model/movemodel.py", "-d1", HERE / f"sdkconfig.{a.env}", "-d2", sr, "-d3", build)
        models = build / "srmodels/srmodels.bin"
        if models.stat().st_size > 0x180000:
            sys.exit(f"The wake words do not fit: {models.stat().st_size} bytes")
        images += [("0x7E0000", PANEL / "build/www_fs.bin"), ("0xA00000", models)]
    if a.first:  # not 0x9000-0xDFFF: the settings of the old Arduino firmware, which are taken over at the first start
        for at, size in (("0x10000", 0x10000), ("0x900000", 0x100000)):
            empty = build / f"empty_{at}.bin"
            empty.write_bytes(b"\xff" * size)
            images.append((at, empty))
    run(PYTHON, ESPTOOL, "--chip", "esp32", "--port", a.port, "--baud", "921600", "--before", "default_reset", "--after", "hard_reset",
        "write_flash", "-z", "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "16MB", *[v for pair in images for v in pair])


main()
