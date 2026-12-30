#!/usr/bin/env python3
"""Build, inspect, and verify RR3-SWITCH read-time hot-patch overlay (`edits.bin`).

Inspired by tlou-nx's read-time `edits.bin` overlay pattern: instead of repacking
a 4 GB DLC NSP when iterating on vehicle textures (.dds.z), models (.m3g),
configs (.plist/.xml), or shaders, package targeted byte-range hunks or
full-file replacements into `sdmc:/switch/rr3-native-rehost/edits.bin`.

Binary format ("RR3E" v1, little-endian — matches include/rr3/edits_bin.hpp):
  Header (32 B):
    magic[4] = b"RR3E"
    version  = 1
    entryCount (u32)
    flags      (u32) = 0
    payloadCrc32 (u32) — IEEE CRC32 over bytes [32 .. totalBytes)
    totalBytes   (u32)
    reserved     (u64) = 0
  Entry table (entryCount * 40 B at offset 32):
    pathHash    (u64) — FNV-1a 64-bit hash of normalized lowercase path
    pathOffset  (u32)
    pathLength  (u32)
    fileOffset  (u64)
    dataOffset  (u32)
    dataLength  (u32)
    expectCrc32 (u32)
    entryFlags  (u32) — bit0=ReplaceFile, bit1=VerifyExpectCrc
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable, List, Sequence

MAGIC = b"RR3E"
VERSION = 1
HEADER_STRUCT = struct.Struct("<4sIIIIIQ")
ENTRY_STRUCT = struct.Struct("<QIIQIIII")

FLAG_REPLACE_FILE = 1 << 0
FLAG_VERIFY_EXPECT_CRC = 1 << 1
MAX_OVERLAY_BYTES = 32 * 1024 * 1024


def fnv1a_64(text: bytes) -> int:
    h = 14695981039346656037
    for b in text:
        h ^= b
        h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def crc32_ieee(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def normalize_edits_path(raw: str) -> str:
    """Must match rr3::normalizeEditsPath() in include/rr3/edits_bin.hpp."""
    s = raw.replace("\\", "/").lower()
    while "//" in s:
        s = s.replace("//", "/")

    prepend_files = False
    if "/files/" in s:
        s = s[s.index("/files/") + 1 :]
    elif s.startswith("files/"):
        pass
    elif "/.depot/" in s:
        s = s[s.index("/.depot/") + 1 :]
        prepend_files = True
    elif s.startswith(".depot/"):
        prepend_files = True
    elif "/doc/" in s:
        s = s[s.index("/doc/") + 1 :]
    elif s.startswith("doc/"):
        pass
    else:
        if ":/" in s:
            s = s[s.index(":/") + 2 :]
        s = s.lstrip("/")
        prefix = "switch/rr3-native-rehost/"
        if s.startswith(prefix):
            s = s[len(prefix) :]

    if prepend_files:
        s = "files/" + s
    return s


@dataclass
class EditSpec:
    path: str
    data: bytes
    file_offset: int = 0
    replace_file: bool = False
    expect_bytes: bytes | None = None
    expect_crc32: int | None = None


def diff_files_to_hunks(
    target_path: str,
    orig_bytes: bytes,
    new_bytes: bytes,
    merge_gap: int = 32,
    verify_crc: bool = True,
) -> List[EditSpec]:
    """Compute minimal byte-range hunks between orig and new, or ReplaceFile if size differs."""
    if len(orig_bytes) != len(new_bytes):
        return [EditSpec(path=target_path, data=new_bytes, replace_file=True)]

    hunks: List[tuple[int, int]] = []
    n = len(orig_bytes)
    i = 0
    while i < n:
        if orig_bytes[i] != new_bytes[i]:
            start = i
            while i < n and orig_bytes[i] != new_bytes[i]:
                i += 1
            if hunks and start - hunks[-1][1] <= merge_gap:
                hunks[-1] = (hunks[-1][0], i)
            else:
                hunks.append((start, i))
        else:
            i += 1

    specs: List[EditSpec] = []
    for start, end in hunks:
        specs.append(
            EditSpec(
                path=target_path,
                file_offset=start,
                data=new_bytes[start:end],
                replace_file=False,
                expect_bytes=orig_bytes[start:end] if verify_crc else None,
            )
        )
    return specs


def build_edits_blob(specs: Sequence[EditSpec]) -> bytes:
    if not specs:
        raise ValueError("Cannot build edits.bin with 0 entries")

    norm_entries: List[tuple[bytes, int, EditSpec, int, int]] = []
    for spec in specs:
        norm = normalize_edits_path(spec.path)
        if not norm:
            raise ValueError(f"Empty normalized path for {spec.path!r}")
        norm_bytes = norm.encode("utf-8")
        flags = 0
        expect_crc = 0
        if spec.replace_file:
            flags |= FLAG_REPLACE_FILE
        else:
            if spec.expect_bytes is not None:
                flags |= FLAG_VERIFY_EXPECT_CRC
                expect_crc = crc32_ieee(spec.expect_bytes)
            elif spec.expect_crc32 is not None:
                flags |= FLAG_VERIFY_EXPECT_CRC
                expect_crc = spec.expect_crc32 & 0xFFFFFFFF
        norm_entries.append((norm_bytes, fnv1a_64(norm_bytes), spec, flags, expect_crc))

    entry_count = len(norm_entries)
    table_size = entry_count * ENTRY_STRUCT.size
    cursor = HEADER_STRUCT.size + table_size

    path_offsets: List[int] = []
    path_blob = bytearray()
    seen_paths: dict[bytes, int] = {}
    for norm_bytes, _, _, _, _ in norm_entries:
        if norm_bytes in seen_paths:
            path_offsets.append(seen_paths[norm_bytes])
        else:
            off = cursor + len(path_blob)
            seen_paths[norm_bytes] = off
            path_offsets.append(off)
            path_blob.extend(norm_bytes)
            path_blob.append(0)

    # Align data section to 8 bytes for clean DMA/cache reads
    while (cursor + len(path_blob)) % 8 != 0:
        path_blob.append(0)

    data_base = cursor + len(path_blob)
    data_blob = bytearray()
    entry_table = bytearray()

    for idx, (norm_bytes, path_hash, spec, flags, expect_crc) in enumerate(norm_entries):
        data_off = data_base + len(data_blob)
        data_blob.extend(spec.data)
        entry_table.extend(
            ENTRY_STRUCT.pack(
                path_hash,
                path_offsets[idx],
                len(norm_bytes),
                0 if spec.replace_file else spec.file_offset,
                data_off,
                len(spec.data),
                expect_crc,
                flags,
            )
        )

    payload = bytes(entry_table) + bytes(path_blob) + bytes(data_blob)
    total_bytes = HEADER_STRUCT.size + len(payload)
    if total_bytes > MAX_OVERLAY_BYTES:
        raise ValueError(f"edits.bin size {total_bytes} exceeds 32 MiB cap")

    payload_crc = crc32_ieee(payload)
    header = HEADER_STRUCT.pack(
        MAGIC, VERSION, entry_count, 0, payload_crc, total_bytes, 0
    )
    return header + payload


def inspect_edits_blob(blob: bytes) -> dict:
    if len(blob) < HEADER_STRUCT.size:
        raise ValueError("File smaller than 32-byte header")
    magic, version, count, flags, expected_crc, total_bytes, reserved = (
        HEADER_STRUCT.unpack_from(blob, 0)
    )
    if magic != MAGIC:
        raise ValueError(f"Bad magic: {magic!r}")
    if version != VERSION:
        raise ValueError(f"Unsupported version: {version}")
    if total_bytes != len(blob):
        raise ValueError(f"Size mismatch: header={total_bytes} actual={len(blob)}")
    actual_crc = crc32_ieee(blob[HEADER_STRUCT.size :])
    if actual_crc != expected_crc:
        raise ValueError(
            f"CRC32 mismatch: header=0x{expected_crc:08x} actual=0x{actual_crc:08x}"
        )

    entries = []
    pos = HEADER_STRUCT.size
    for _ in range(count):
        (
            path_hash,
            path_off,
            path_len,
            file_off,
            data_off,
            data_len,
            expect_crc,
            entry_flags,
        ) = ENTRY_STRUCT.unpack_from(blob, pos)
        pos += ENTRY_STRUCT.size
        path_bytes = blob[path_off : path_off + path_len]
        assert blob[path_off + path_len] == 0, "Unterminated path"
        assert fnv1a_64(path_bytes) == path_hash, "Path hash mismatch"
        entries.append(
            {
                "path": path_bytes.decode("utf-8"),
                "file_offset": file_off,
                "data_length": data_len,
                "replace_file": bool(entry_flags & FLAG_REPLACE_FILE),
                "verify_expect_crc": bool(entry_flags & FLAG_VERIFY_EXPECT_CRC),
                "expect_crc32": f"0x{expect_crc:08x}",
                "data_crc32": f"0x{crc32_ieee(blob[data_off : data_off + data_len]):08x}",
            }
        )
    return {
        "version": version,
        "entry_count": count,
        "total_bytes": total_bytes,
        "payload_crc32": f"0x{actual_crc:08x}",
        "entries": entries,
    }


def load_specs_from_json(spec_path: Path) -> List[EditSpec]:
    doc = json.loads(spec_path.read_text(encoding="utf-8"))
    base_dir = spec_path.parent
    specs: List[EditSpec] = []
    for item in doc.get("edits", []):
        target = item["path"]
        mode = item.get("mode", "replace")
        if mode == "replace":
            if "file" in item:
                data = (base_dir / item["file"]).read_bytes()
            elif "hex" in item:
                data = bytes.fromhex(item["hex"])
            elif "text" in item:
                data = item["text"].encode("utf-8")
            else:
                raise ValueError(f"Replace entry missing file/hex/text: {item}")
            specs.append(EditSpec(path=target, data=data, replace_file=True))
        elif mode == "patch":
            offset = int(item["offset"], 0) if isinstance(item["offset"], str) else int(item["offset"])
            if "hex" in item:
                data = bytes.fromhex(item["hex"])
            elif "text" in item:
                data = item["text"].encode("utf-8")
            elif "file" in item:
                data = (base_dir / item["file"]).read_bytes()
            else:
                raise ValueError(f"Patch entry missing hex/text/file: {item}")
            expect_bytes = bytes.fromhex(item["expect_hex"]) if "expect_hex" in item else None
            expect_crc = (
                int(item["expect_crc32"], 0)
                if "expect_crc32" in item
                else None
            )
            specs.append(
                EditSpec(
                    path=target,
                    file_offset=offset,
                    data=data,
                    replace_file=False,
                    expect_bytes=expect_bytes,
                    expect_crc32=expect_crc,
                )
            )
        elif mode == "diff":
            orig = (base_dir / item["orig"]).read_bytes()
            new = (base_dir / item["new"]).read_bytes()
            specs.extend(
                diff_files_to_hunks(
                    target, orig, new, verify_crc=bool(item.get("verify_crc", True))
                )
            )
        else:
            raise ValueError(f"Unknown edit mode {mode!r}")
    return specs


def main(argv: Iterable[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Build or inspect RR3-SWITCH edits.bin")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="Build edits.bin from JSON spec or CLI entries")
    p_build.add_argument("-o", "--output", required=True, type=Path, help="Output edits.bin path")
    p_build.add_argument("--spec", type=Path, help="JSON spec file describing edits")
    p_build.add_argument(
        "--replace",
        action="append",
        default=[],
        metavar="GUEST_PATH=LOCAL_FILE",
        help="Add a full-file replacement entry",
    )
    p_build.add_argument(
        "--diff",
        action="append",
        default=[],
        metavar="GUEST_PATH=ORIG_FILE:NEW_FILE",
        help="Compute byte-range hunks (or ReplaceFile) from two local files",
    )

    p_inspect = sub.add_parser("inspect", help="Validate CRC32 and list entries in edits.bin")
    p_inspect.add_argument("input", type=Path)

    args = parser.parse_args(list(argv) if argv is not None else None)
    if args.cmd == "inspect":
        info = inspect_edits_blob(args.input.read_bytes())
        print(json.dumps(info, indent=2, ensure_ascii=False))
        return 0

    specs: List[EditSpec] = []
    if args.spec:
        specs.extend(load_specs_from_json(args.spec))
    for item in args.replace:
        guest_path, local_path = item.split("=", 1)
        specs.append(
            EditSpec(
                path=guest_path,
                data=Path(local_path).read_bytes(),
                replace_file=True,
            )
        )
    for item in args.diff:
        guest_path, pair = item.split("=", 1)
        orig_p, new_p = pair.split(":", 1)
        specs.extend(
            diff_files_to_hunks(
                guest_path,
                Path(orig_p).read_bytes(),
                Path(new_p).read_bytes(),
            )
        )

    blob = build_edits_blob(specs)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(blob)
    info = inspect_edits_blob(blob)
    print(
        f"Built {args.output} ({info['total_bytes']} B, {info['entry_count']} entries, "
        f"crc32={info['payload_crc32']})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
