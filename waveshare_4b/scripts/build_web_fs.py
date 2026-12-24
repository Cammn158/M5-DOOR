#!/usr/bin/env python3
"""Gzip waveshare_4b web_ui assets and pack LittleFS image www_fs.bin (0x120000 = 1.125MB)."""

import argparse
import gzip
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

MAX_GZIP_BYTES = 49152
PART_SIZE_BYTES = 0x120000  # 1,179,648 B (matches partitions_4b_16m.csv www_fs)
BLOCK_SIZE = 4096
BLOCK_COUNT = PART_SIZE_BYTES // BLOCK_SIZE


def gzip_web_ui(src_dir: Path, staging_dir: Path) -> tuple[list[dict], int, int]:
    if not src_dir.is_dir():
        raise FileNotFoundError(f"web_ui directory not found: {src_dir}")
    if staging_dir.exists():
        shutil.rmtree(staging_dir)
    staging_dir.mkdir(parents=True, exist_ok=True)

    manifest = []
    total_raw = 0
    total_gz = 0
    for root, _, files in os.walk(src_dir):
        for fname in sorted(files):
            src_file = Path(root) / fname
            rel = src_file.relative_to(src_dir)
            if rel.suffix == ".gz":
                continue
            dst_file = staging_dir / f"{rel.as_posix()}.gz"
            dst_file.parent.mkdir(parents=True, exist_ok=True)
            raw_bytes = src_file.read_bytes()
            gz_bytes = gzip.compress(raw_bytes, compresslevel=9, mtime=0)
            dst_file.write_bytes(gz_bytes)
            total_raw += len(raw_bytes)
            total_gz += len(gz_bytes)
            manifest.append({"file": rel.as_posix(), "raw_bytes": len(raw_bytes), "gz_bytes": len(gz_bytes)})
    return manifest, total_raw, total_gz


def find_mklittlefs() -> str | None:
    exe = shutil.which("mklittlefs") or shutil.which("mklittlefs.exe")
    if exe:
        return exe
    pio = Path.home() / ".platformio" / "packages" / "tool-mklittlefs" / "mklittlefs.exe"
    return str(pio) if pio.is_file() else None


def pack_littlefs(staging_dir: Path, out_bin: Path) -> str:
    try:
        from littlefs import LittleFS  # type: ignore

        fs = LittleFS(block_size=BLOCK_SIZE, block_count=BLOCK_COUNT, prog_size=256, read_size=256)
        for root, dirs, files in os.walk(staging_dir):
            rel_root = Path(root).relative_to(staging_dir)
            if rel_root.as_posix() != ".":
                try:
                    fs.mkdir(f"/{rel_root.as_posix()}")
                except FileExistsError:
                    pass
            for d in sorted(dirs):
                sub = (rel_root / d).as_posix() if rel_root.as_posix() != "." else d
                try:
                    fs.mkdir(f"/{sub}")
                except FileExistsError:
                    pass
            for fname in sorted(files):
                src_path = Path(root) / fname
                rel_path = (rel_root / fname).as_posix() if rel_root.as_posix() != "." else fname
                with fs.open(f"/{rel_path}", "wb") as fh:
                    fh.write(src_path.read_bytes())
        out_bin.parent.mkdir(parents=True, exist_ok=True)
        out_bin.write_bytes(fs.context.buffer)
        return "littlefs-python"
    except ImportError:
        pass

    exe = find_mklittlefs()
    if not exe:
        raise RuntimeError("Neither littlefs-python nor mklittlefs found")
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    cmd = [exe, "-c", str(staging_dir), "-b", str(BLOCK_SIZE), "-p", "256", "-s", str(PART_SIZE_BYTES), str(out_bin)]
    res = subprocess.run(cmd, check=False, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"mklittlefs failed: {res.stderr or res.stdout}")
    return "mklittlefs"


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser()
    parser.add_argument("--src", type=Path, default=root / "web_ui")
    parser.add_argument("--staging", type=Path, default=root / "build" / "www_staging")
    parser.add_argument("--out", type=Path, default=root / "build" / "www_fs.bin")
    args = parser.parse_args()

    manifest, total_raw, total_gz = gzip_web_ui(args.src, args.staging)
    print(f"Web UI: raw={total_raw} B, gzipped={total_gz} B (budget < {MAX_GZIP_BYTES} B)")
    packer = pack_littlefs(args.staging, args.out)
    print(f"OK ({packer}): {args.out} ({args.out.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
