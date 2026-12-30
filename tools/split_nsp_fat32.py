#!/usr/bin/env python3
"""Split a >4 GiB Nintendo Switch .nsp into a FAT32 Archive-bit (+A) split folder.

NOTE:
  - If you install via USB cable using DBI (Run MTP responder -> 5: MicroSD Install),
    Tinfoil USB, or Awoo + NS-USBLoader, you do NOT need to split the .nsp at all!
    Horizon OS automatically stores the installed NCA in 4 GiB-safe chunks on FAT32.
  - Use this script ONLY if you want to copy the installer directly onto a FAT32 SD
    card via a card reader and install offline on the Switch (supported by DBI,
    Goldleaf, Tinfoil, and Awoo).
"""
from __future__ import annotations

import argparse
import ctypes
import os
import sys
from pathlib import Path

# Official Nintendo Switch FAT32 archive split size: 0xFFFF0000 = 4,294,901,760 bytes (< 4 GiB)
SWITCH_FAT32_CHUNK_SIZE = 0xFFFF0000
FILE_ATTRIBUTE_ARCHIVE = 0x20


def split_nsp_for_fat32(nsp_path: Path, out_dir: Path) -> None:
    if not nsp_path.is_file():
        raise FileNotFoundError(f"NSP not found: {nsp_path}")
    total = nsp_path.stat().st_size
    out_dir.mkdir(parents=True, exist_ok=True)
    num_parts = (total + SWITCH_FAT32_CHUNK_SIZE - 1) // SWITCH_FAT32_CHUNK_SIZE
    print(f"Splitting {nsp_path.name} ({total:,} bytes) into {num_parts} FAT32 chunks -> {out_dir}")

    buf_sz = 16 * 1024 * 1024
    with nsp_path.open("rb") as fin:
        for idx in range(num_parts):
            part_path = out_dir / f"{idx:02d}"
            rem = min(SWITCH_FAT32_CHUNK_SIZE, total - idx * SWITCH_FAT32_CHUNK_SIZE)
            with part_path.open("wb") as fout:
                while rem > 0:
                    blk = fin.read(min(buf_sz, rem))
                    if not blk:
                        raise IOError(f"Unexpected EOF at part {idx:02d}")
                    fout.write(blk)
                    rem -= len(blk)
            print(f"  wrote {part_path.name} ({part_path.stat().st_size:,} bytes)")

    # Mark output folder with FAT32/Windows Archive bit (+A) so Switch installers recognize it as one NSP!
    if sys.platform == "win32":
        attrs = ctypes.windll.kernel32.GetFileAttributesW(str(out_dir))
        if attrs != -1:
            ctypes.windll.kernel32.SetFileAttributesW(str(out_dir), attrs | FILE_ATTRIBUTE_ARCHIVE)
            print("Set Archive attribute (+A) on split NSP folder.")


def main() -> int:
    ap = argparse.ArgumentParser(description="Split a >4 GiB Switch .nsp for offline FAT32 SD copy.")
    ap.add_argument("nsp", type=Path, help="Input .nsp file")
    ap.add_argument("-o", "--out", type=Path, default=None, help="Output split .nsp folder (default: <stem>_fat32.nsp)")
    args = ap.parse_args()
    out = args.out or args.nsp.with_name(args.nsp.stem + "_fat32.nsp")
    split_nsp_for_fat32(args.nsp, out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
