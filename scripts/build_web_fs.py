#!/usr/bin/env python3
"""Gzip web_ui assets (<40KB budget) and pack LittleFS image www_fs.bin (<2MB)."""

import argparse
import gzip
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

MAX_GZIP_BYTES = 40960  # 40 KB
PART_SIZE_BYTES = 0x200000  # 2 MB (www_fs partition in partitions_core2_16m.csv)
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
            manifest.append(
                {
                    "file": rel.as_posix(),
                    "staged": f"{rel.as_posix()}.gz",
                    "raw_bytes": len(raw_bytes),
                    "gz_bytes": len(gz_bytes),
                }
            )

    return manifest, total_raw, total_gz


def pack_with_littlefs_python(staging_dir: Path, out_bin: Path) -> bool:
    try:
        from littlefs import LittleFS  # type: ignore
    except ImportError:
        return False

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
    return True


def pack_with_mklittlefs(staging_dir: Path, out_bin: Path) -> bool:
    exe = shutil.which("mklittlefs") or shutil.which("mklittlefs.exe")
    if not exe:
        return False

    out_bin.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        exe,
        "-c",
        str(staging_dir),
        "-b",
        str(BLOCK_SIZE),
        "-p",
        "256",
        "-s",
        str(PART_SIZE_BYTES),
        str(out_bin),
    ]
    res = subprocess.run(cmd, check=False, capture_output=True, text=True)
    if res.returncode != 0:
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        raise RuntimeError(f"mklittlefs failed with exit code {res.returncode}")
    return True


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description="Build gzipped web_ui LittleFS image")
    parser.add_argument("--src", type=Path, default=repo_root / "web_ui")
    parser.add_argument("--staging", type=Path, default=repo_root / "build" / "www_staging")
    parser.add_argument("--out", type=Path, default=repo_root / "build" / "www_fs.bin")
    parser.add_argument("--verify-only", action="store_true", help="Only gzip and verify <40KB budget")
    args = parser.parse_args()

    manifest, total_raw, total_gz = gzip_web_ui(args.src, args.staging)
    if not manifest:
        print("ERROR: No web_ui assets found.", file=sys.stderr)
        return 1

    print("Web UI Gzip Manifest:")
    for item in manifest:
        print(f"  - {item['staged']:24s} raw={item['raw_bytes']:6d} B  gz={item['gz_bytes']:6d} B")
    print(f"Total: raw={total_raw} B, gzipped={total_gz} B (budget < {MAX_GZIP_BYTES} B)")

    manifest_path = args.staging.parent / "www_manifest.json"
    manifest_path.write_text(
        json.dumps(
            {
                "total_raw_bytes": total_raw,
                "total_gz_bytes": total_gz,
                "budget_bytes": MAX_GZIP_BYTES,
                "partition_bytes": PART_SIZE_BYTES,
                "files": manifest,
            },
            indent=2,
        ),
        encoding="utf-8",
    )

    if total_gz >= MAX_GZIP_BYTES:
        print(f"ERROR: Gzipped payload {total_gz} B exceeds {MAX_GZIP_BYTES} B limit!", file=sys.stderr)
        return 1

    if args.verify_only:
        print("OK (--verify-only): Web UI gzip budget passed.")
        return 0

    if pack_with_littlefs_python(args.staging, args.out):
        packer = "littlefs-python"
    elif pack_with_mklittlefs(args.staging, args.out):
        packer = "mklittlefs"
    else:
        print(
            "NOTICE: Neither 'littlefs-python' nor 'mklittlefs' is installed on host; "
            f"verified gzip budget (<40KB) and wrote manifest to {manifest_path}."
        )
        return 0

    bin_size = args.out.stat().st_size
    if bin_size > PART_SIZE_BYTES:
        print(f"ERROR: {args.out} size {bin_size} B exceeds 2MB ({PART_SIZE_BYTES} B)!", file=sys.stderr)
        return 1

    print(f"OK ({packer}): Packed {args.out} ({bin_size} B / {PART_SIZE_BYTES} B)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
