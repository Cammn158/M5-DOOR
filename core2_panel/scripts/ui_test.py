"""Talks to a Core2 with the test build (pio run -e core2-panel-test): touches, screenshots and measurements.

Usage: python core2_panel/scripts/ui_test.py [--port COM12] [--out FOLDER] [--reset] STEP...
STEP: a command of main/board/ui_test.cc ("tap 160 100", "phone 1", "mem"...), "wait SECONDS" or "png NAME"
Example: ui_test.py "phone 1" "wait 1" "png home" "tap 40 50" "wait 1" "png call"
"""
import argparse
import struct
import sys
import time
import zlib
from pathlib import Path

import serial

W, H, ZOOM = 320, 240, 2


def write_png(path, pixels):
    """RGB bytes per pixel, each shown as ZOOM x ZOOM points"""
    rows = b""
    for y in range(H):
        rows += (b"\0" + b"".join(p * ZOOM for p in pixels[y * W:(y + 1) * W])) * ZOOM
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    header = struct.pack(">IIBBBBB", W * ZOOM, H * ZOOM, 8, 2, 0, 0, 0)
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


class Core2:
    def __init__(self, port, reset, log):
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout, self.s.dtr, self.s.rts = port, 115200, 0.05, False, False
        self.s.open()
        self.log = log
        self.rest = b""
        if reset:
            self.s.setRTS(True), self.s.setDTR(False)
            time.sleep(0.15)
            self.s.setRTS(False), self.s.setDTR(False)

    def lines(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            self.rest += self.s.read(8192)
            *full, self.rest = self.rest.split(b"\n")
            for line in full:
                yield line.decode("utf-8", "replace").rstrip("\r")

    def wait(self, seconds):
        for line in self.lines(seconds):
            if line.strip():
                self.log(line)

    def command(self, text, seconds=12):
        self.s.write(text.encode() + b"\n")
        for line in self.lines(seconds):
            if line == f"OK {text}":
                return True
            if line.strip():
                self.log(line)
        self.log(f"!! no answer to: {text}")
        return False

    def picture(self, path):
        self.s.write(b"shot\n")
        pixels, reading = [], False
        for line in self.lines(15):
            if line.startswith("SHOT "):
                pixels, reading = [], True
            elif line == "END" and reading:
                break
            elif reading:
                try:
                    for run in line.split():
                        count, color = (int(v, 16) for v in run.split(":"))
                        color = (color >> 8 | color << 8) & 0xFFFF  # the screen wants the high byte first
                        pixels += [bytes((color >> 8 & 0xF8, color >> 3 & 0xFC, color << 3 & 0xF8))] * count
                except ValueError:
                    self.log(line)  # a message of the firmware in between
        if len(pixels) != W * H:
            self.log(f"!! picture {path.name}: {len(pixels)} pixels")
            pixels = (pixels + [b"\xff\0\xff"] * (W * H))[:W * H]
        write_png(path, pixels)
        self.log(f"-> {path}")


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    p = argparse.ArgumentParser()
    p.add_argument("--port", default="COM12")
    p.add_argument("--out", default=".")
    p.add_argument("--reset", action="store_true")
    p.add_argument("steps", nargs="+")
    a = p.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    device = Core2(a.port, a.reset, lambda line: print(line, flush=True))
    for step in a.steps:
        word, _, rest = step.partition(" ")
        if word == "wait":
            device.wait(float(rest))
        elif word == "png":
            device.picture(out / f"{rest}.png")
        else:
            device.command(step)


main()
