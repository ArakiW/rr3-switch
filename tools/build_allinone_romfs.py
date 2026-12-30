#!/usr/bin/env python3
"""Streaming Deduplicated All-in-One Switch RomFS v1 Builder for Real Racing 3 Switch.

Builds ONE unified, deduplicated Switch RomFS v1 image containing:
  1. Core port RomFS (libRealRacing3.so, libc++_shared.so, libfmodex.so, libNimble.so,
     UI fonts, original/.depot overlays, boot splash) -> at /
  2. All 13 RR3 data/*.romfs volumes (core, gui-sd, gui-hd, tracks, vehicles-*,
     hd-tracks, hd-models-1/2, hd-vehicles-1/2/patch) merged & deduplicated in exact
     override precedence (preserving base canonical path casing!) -> at /rr3data/...
  3. Any supplemental apk/ resources -> at /rr3data/files/apk/...
  4. All installed AC car mods (122+) & track mods (69+) incl. preview.png thumbnails
     -> at /mods/cars/... and /mods/tracks/...

Zero temporary file extraction: streams bytes directly from source .romfs volumes and
mod files straight into the output .romfs image at full sequential SSD speed!
"""
from __future__ import annotations

import argparse
import os
import struct
import sys
import time
from dataclasses import dataclass
from pathlib import Path

ROMFS_ENTRY_EMPTY = 0xFFFFFFFF
ROMFS_FILEPARTITION_OFS = 0x200
IVFC_BLOCK_SIZE = 0x4000

# Exact override precedence order (lowest -> highest, matching guest_filesystem.cpp)
DATA_VOLUME_ORDER = [
    "core.romfs",
    "gui-sd.romfs",
    "gui-hd.romfs",
    "tracks.romfs",
    "vehicles-classic.romfs",
    "vehicles-mid.romfs",
    "vehicles-modern.romfs",
    "hd-tracks.romfs",
    "hd-models-2.romfs",
    "hd-models-1.romfs",
    "hd-vehicles-2.romfs",
    "hd-vehicles-1.romfs",
    "hd-vehicles-patch.romfs",
]


@dataclass(slots=True)
class FileSource:
    """Describes where to read the exact bytes of one output RomFS file."""
    romfs_path: str       # Canonical forward-slash path inside output RomFS (no leading '/')
    size: int
    disk_path: Path | None = None
    vol_idx: int = -1     # Index into open volume list when sourced from a .romfs volume
    vol_abs_off: int = 0  # Absolute byte offset inside the source .romfs volume


def align4(n: int) -> int:
    return (n + 3) & ~3


def align16(n: int) -> int:
    return (n + 15) & ~15


def calc_path_hash(parent: int, name_bytes: bytes) -> int:
    h = (parent ^ 123456789) & 0xFFFFFFFF
    for b in name_bytes:
        h = (((h >> 5) | (h << 27)) & 0xFFFFFFFF) ^ b
    return h


def romfs_hash_table_count(n: int) -> int:
    if n < 3:
        return 3
    if n < 19:
        return n | 1
    c = n
    while (
        c % 2 == 0 or c % 3 == 0 or c % 5 == 0 or c % 7 == 0
        or c % 11 == 0 or c % 13 == 0 or c % 17 == 0
    ):
        c += 1
    return c


def parse_romfs_entries(vol_path: Path) -> list[tuple[str, int, int]]:
    """Return list of (rel_path, abs_data_offset, data_size) for a Switch RomFS v1 file."""
    with vol_path.open("rb") as f:
        hdr = f.read(0x50)
        if len(hdr) < 0x50:
            raise ValueError(f"Truncated RomFS header in {vol_path}")
        (
            hdr_sz,
            _dh_off, _dh_sz,
            dir_tbl_off, dir_tbl_sz,
            _fh_off, _fh_sz,
            file_tbl_off, file_tbl_sz,
            data_off,
        ) = struct.unpack("<10Q", hdr)
        if hdr_sz != 0x50:
            raise ValueError(f"Unexpected RomFS header size {hdr_sz:#x} in {vol_path}")
        f.seek(dir_tbl_off)
        dir_tbl = f.read(dir_tbl_sz)
        f.seek(file_tbl_off)
        file_tbl = f.read(file_tbl_sz)

    dir_paths: dict[int, str] = {}

    def walk_dir(doff: int, prefix: str):
        parent, sibling, child, _first_file, _h, name_len = struct.unpack_from("<6I", dir_tbl, doff)
        name = dir_tbl[doff + 24 : doff + 24 + name_len].decode("utf-8")
        cur = f"{prefix}/{name}" if prefix else name
        dir_paths[doff] = cur
        c = child
        while c != ROMFS_ENTRY_EMPTY:
            walk_dir(c, cur)
            c = struct.unpack_from("<I", dir_tbl, c + 4)[0]

    walk_dir(0, "")

    entries: list[tuple[str, int, int]] = []
    foff = 0
    ft_len = len(file_tbl)
    while foff + 32 <= ft_len:
        parent, _sib, rel_data_off, data_sz, _h, name_len = struct.unpack_from("<2I2Q2I", file_tbl, foff)
        name = file_tbl[foff + 32 : foff + 32 + name_len].decode("utf-8")
        dpath = dir_paths.get(parent, "")
        rel = f"{dpath}/{name}" if dpath else name
        entries.append((rel, data_off + rel_data_off, data_sz))
        foff += 32 + align4(name_len)
    return entries


def collect_all_sources(
    core_romfs_dir: Path,
    data_dir: Path,
    mods_dir: Path,
    apk_dir: Path | None,
    depot_dir: Path | None = None,
) -> tuple[list[FileSource], list[Path]]:
    t0 = time.time()
    all_files: dict[str, FileSource] = {}  # exact output path -> FileSource
    vol_paths: list[Path] = []

    # 1. Core port RomFS files at root /
    core_count = 0
    for f in sorted(core_romfs_dir.rglob("*")):
        if f.is_file():
            rel = f.relative_to(core_romfs_dir).as_posix()
            all_files[rel] = FileSource(romfs_path=rel, size=f.stat().st_size, disk_path=f)
            core_count += 1
    print(f"[1/4] Core RomFS: {core_count} files", flush=True)

    # 2. Deduplicated RR3 data/*.romfs volumes under /rr3data/...
    # Track case-insensitive map under /rr3data so HD volumes with Livery/ or Tracks/
    # casing seamlessly replace base volume entries while PRESERVING base canonical casing!
    rr3data_lower_to_canon: dict[str, str] = {}
    raw_vol_files = 0
    raw_vol_bytes = 0
    for vol_name in DATA_VOLUME_ORDER:
        vp = data_dir / vol_name
        if not vp.is_file():
            continue
        v_idx = len(vol_paths)
        vol_paths.append(vp)
        entries = parse_romfs_entries(vp)
        ov = 0
        v_bytes = 0
        for rel, abs_off, sz in entries:
            raw_vol_files += 1
            raw_vol_bytes += sz
            v_bytes += sz
            rel_clean = rel.lstrip("/")
            key_l = rel_clean.lower()
            if key_l in rr3data_lower_to_canon:
                canon_out = rr3data_lower_to_canon[key_l]
                ov += 1
            else:
                canon_out = f"rr3data/{rel_clean}"
                rr3data_lower_to_canon[key_l] = canon_out
            all_files[canon_out] = FileSource(
                romfs_path=canon_out,
                size=sz,
                vol_idx=v_idx,
                vol_abs_off=abs_off,
            )
        print(
            f"      + {vol_name:26s}: {len(entries):6d} files ({v_bytes/1024/1024:7.1f} MB, replaced {ov:5d})",
            flush=True,
        )
    dedup_data_bytes = sum(fs.size for k, fs in all_files.items() if k.startswith("rr3data/"))
    print(
        f"[2/4] RR3 Data Volumes merged: {len(rr3data_lower_to_canon):,} unique files "
        f"({dedup_data_bytes/1024/1024/1024:.3f} GB, saved {(raw_vol_bytes - dedup_data_bytes)/1024/1024/1024:.3f} GB vs raw!)",
        flush=True,
    )

    # 3. Optional supplemental apk/ files (only if missing from core.romfs)
    apk_added = 0
    if apk_dir and apk_dir.is_dir():
        for f in sorted(apk_dir.rglob("*")):
            if not f.is_file():
                continue
            rel_sub = f"files/apk/{f.relative_to(apk_dir).as_posix()}"
            if rel_sub.lower() not in rr3data_lower_to_canon:
                out_p = f"rr3data/{rel_sub}"
                rr3data_lower_to_canon[rel_sub.lower()] = out_p
                all_files[out_p] = FileSource(romfs_path=out_p, size=f.stat().st_size, disk_path=f)
                apk_added += 1
    print(f"[3/5] Supplemental APK files added: {apk_added}", flush=True)

    # 3b. Supplemental static .depot/ assets missing from data/*.romfs (e.g. Tracks/Tutorial/processed/low/tutorial.m3g
    # & tutorial.pvs, Tracks/Menu/processed/reflection_cube*.dds, Tracks/spa/circuit/low/*, startup splash pvr.z).
    # CRITICAL: NEVER copy stale SD asset_list_*.txt or ancient Android .etc.dds.z* leftovers into /rr3data/files/.depot/,
    # because stale asset_list_track_common.txt / asset_list_vehicle_*.txt in .depot/ override core.romfs's DXT manifests
    # and trigger an infinite assetManDownloadPackH download loop on virgin SD cards!
    depot_added = 0
    depot_bytes = 0
    _DEPOT_WHITELIST_PREFIXES = (
        "tracks/tutorial/",
        "tracks/menu/processed/reflection_cube",
        "tracks/spa/circuit/low/",
        "gui_assets/2048x1536/loading_icon/",
        "gui_assets/2048x1536/splash/",
    )
    if depot_dir and depot_dir.is_dir():
        for f in sorted(depot_dir.rglob("*")):
            if not f.is_file():
                continue
            rel_posix = f.relative_to(depot_dir).as_posix()
            rel_l = rel_posix.lower()
            fn_l = f.name.lower()
            if not rel_l.startswith(_DEPOT_WHITELIST_PREFIXES):
                continue
            if fn_l.startswith("asset_list") or ".etc.dds.z" in fn_l or ".2.dat" in fn_l or fn_l.endswith(".bak"):
                continue
            rel_sub = f"files/.depot/{rel_posix}"
            if rel_sub.lower() not in rr3data_lower_to_canon:
                out_p = f"rr3data/{rel_sub}"
                sz = f.stat().st_size
                rr3data_lower_to_canon[rel_sub.lower()] = out_p
                all_files[out_p] = FileSource(romfs_path=out_p, size=sz, disk_path=f)
                depot_added += 1
                depot_bytes += sz
    print(
        f"[4/5] Supplemental static .depot/ assets added: {depot_added:,} files "
        f"({depot_bytes/1024/1024:.2f} MB, guarantees virgin-SD standalone boot with ZERO stale asset_lists!)",
        flush=True,
    )

    # 4. Installed AC Car & Track Mods (skip hidden dot-dirs like mods/cars/.csp_decrypt!)
    mod_count = 0
    mod_bytes = 0
    car_dirs = 0
    trk_dirs = 0
    for kind in ("cars", "tracks"):
        kdir = mods_dir / kind
        if not kdir.is_dir():
            continue
        for mdir in sorted(kdir.iterdir()):
            if not mdir.is_dir() or mdir.name.startswith("."):
                continue
            if not (mdir / "mod.json").is_file():
                continue
            if kind == "cars":
                car_dirs += 1
            else:
                trk_dirs += 1
            for f in sorted(mdir.rglob("*")):
                if not f.is_file():
                    continue
                rel = f"mods/{kind}/{mdir.name}/{f.relative_to(mdir).as_posix()}"
                sz = f.stat().st_size
                all_files[rel] = FileSource(romfs_path=rel, size=sz, disk_path=f)
                mod_count += 1
                mod_bytes += sz
    print(
        f"[4/4] AC Mods ({car_dirs} cars + {trk_dirs} tracks): {mod_count:,} files "
        f"({mod_bytes/1024/1024/1024:.3f} GB)  [scan took {time.time()-t0:.1f}s]",
        flush=True,
    )

    ordered = [all_files[k] for k in sorted(all_files.keys())]
    return ordered, vol_paths


class _DirNode:
    __slots__ = ("name", "name_bytes", "parent", "subdirs", "files", "entry_offset", "sibling_offset", "child_offset", "first_file_offset")

    def __init__(self, name: str, parent: "_DirNode | None"):
        self.name = name
        self.name_bytes = name.encode("utf-8")
        self.parent = parent
        self.subdirs: dict[str, _DirNode] = {}
        self.files: list[tuple[str, bytes, FileSource, int]] = []  # (name, name_bytes, src, entry_off)
        self.entry_offset = 0
        self.sibling_offset = ROMFS_ENTRY_EMPTY
        self.child_offset = ROMFS_ENTRY_EMPTY
        self.first_file_offset = ROMFS_ENTRY_EMPTY


def write_switch_romfs(out_path: Path, sources: list[FileSource], vol_paths: list[Path]) -> int:
    t0 = time.time()
    root = _DirNode("", None)
    root.parent = root

    # Build directory tree in O(N)
    for src in sources:
        parts = src.romfs_path.split("/")
        cur = root
        for d in parts[:-1]:
            nxt = cur.subdirs.get(d)
            if nxt is None:
                nxt = _DirNode(d, cur)
                cur.subdirs[d] = nxt
            cur = nxt
        fname = parts[-1]
        cur.files.append((fname, fname.encode("utf-8"), src, 0))

    # Flatten directories in deterministic sorted DFS order and assign entry offsets
    all_dirs: list[_DirNode] = []
    all_file_nodes: list[tuple[_DirNode, str, bytes, FileSource, int, int, int]] = []
    # Each tuple: (parent_dir, fname, name_bytes, src, entry_off, sibling_off, data_off)

    dir_tbl_size = 0
    file_tbl_size = 0

    def assign_dir_tree(node: _DirNode):
        nonlocal dir_tbl_size
        node.entry_offset = dir_tbl_size
        dir_tbl_size += 0x18 + (0 if node is root else align4(len(node.name_bytes)))
        all_dirs.append(node)
        sorted_sub_keys = sorted(node.subdirs.keys())
        sub_nodes = [node.subdirs[k] for k in sorted_sub_keys]
        for sub in sub_nodes:
            assign_dir_tree(sub)
        if sub_nodes:
            node.child_offset = sub_nodes[0].entry_offset
            for i in range(len(sub_nodes) - 1):
                sub_nodes[i].sibling_offset = sub_nodes[i + 1].entry_offset

    assign_dir_tree(root)

    # Sort files per directory and assign file entry offsets + 16-byte aligned data offsets
    data_cursor = 0
    for dnode in all_dirs:
        if not dnode.files:
            continue
        dnode.files.sort(key=lambda x: x[0])
        f_offs: list[int] = []
        for _fn, nb, _src, _ in dnode.files:
            f_offs.append(file_tbl_size)
            file_tbl_size += 0x20 + align4(len(nb))
        dnode.first_file_offset = f_offs[0]
        for i, (fn, nb, src, _) in enumerate(dnode.files):
            sib_off = f_offs[i + 1] if (i + 1) < len(f_offs) else ROMFS_ENTRY_EMPTY
            data_cursor = align16(data_cursor)
            data_off = data_cursor
            data_cursor += src.size
            all_file_nodes.append((dnode, fn, nb, src, f_offs[i], sib_off, data_off))

    file_part_size = data_cursor
    num_dirs = len(all_dirs)
    num_files = len(all_file_nodes)
    dir_hash_cnt = romfs_hash_table_count(num_dirs)
    file_hash_cnt = romfs_hash_table_count(num_files)
    dir_hash_size = dir_hash_cnt * 4
    file_hash_size = file_hash_cnt * 4

    dir_hash_ofs = align4(ROMFS_FILEPARTITION_OFS + file_part_size)
    dir_tbl_ofs = dir_hash_ofs + dir_hash_size
    file_hash_ofs = dir_tbl_ofs + dir_tbl_size
    file_tbl_ofs = file_hash_ofs + file_hash_size
    unpadded_total = file_tbl_ofs + file_tbl_size

    print(
        f"Metadata ready in {time.time()-t0:.1f}s: dirs={num_dirs:,}, files={num_files:,}, "
        f"data={file_part_size/1024/1024/1024:.3f} GB, total={unpadded_total/1024/1024/1024:.3f} GB",
        flush=True,
    )

    # Build hash tables & metadata tables in RAM (only ~6 MB total!)
    dir_hash = [ROMFS_ENTRY_EMPTY] * dir_hash_cnt
    dir_tbl_buf = bytearray(dir_tbl_size)
    for dnode in all_dirs:
        p_off = 0 if dnode is root else dnode.parent.entry_offset
        h = calc_path_hash(p_off, dnode.name_bytes)
        bucket = h % dir_hash_cnt
        prev_head = dir_hash[bucket]
        dir_hash[bucket] = dnode.entry_offset
        struct.pack_into(
            "<6I",
            dir_tbl_buf,
            dnode.entry_offset,
            p_off,
            dnode.sibling_offset,
            dnode.child_offset,
            dnode.first_file_offset,
            prev_head,
            len(dnode.name_bytes),
        )
        if dnode.name_bytes:
            dir_tbl_buf[dnode.entry_offset + 24 : dnode.entry_offset + 24 + len(dnode.name_bytes)] = dnode.name_bytes

    file_hash = [ROMFS_ENTRY_EMPTY] * file_hash_cnt
    file_tbl_buf = bytearray(file_tbl_size)
    for dnode, _fn, nb, src, entry_off, sib_off, data_off in all_file_nodes:
        p_off = dnode.entry_offset
        h = calc_path_hash(p_off, nb)
        bucket = h % file_hash_cnt
        prev_head = file_hash[bucket]
        file_hash[bucket] = entry_off
        struct.pack_into(
            "<2I2Q2I",
            file_tbl_buf,
            entry_off,
            p_off,
            sib_off,
            data_off,
            src.size,
            prev_head,
            len(nb),
        )
        file_tbl_buf[entry_off + 32 : entry_off + 32 + len(nb)] = nb

    dir_hash_bytes = struct.pack(f"<{dir_hash_cnt}I", *dir_hash)
    file_hash_bytes = struct.pack(f"<{file_hash_cnt}I", *file_hash)

    header = struct.pack(
        "<10Q",
        0x50,
        dir_hash_ofs, dir_hash_size,
        dir_tbl_ofs, dir_tbl_size,
        file_hash_ofs, file_hash_size,
        file_tbl_ofs, file_tbl_size,
        ROMFS_FILEPARTITION_OFS,
    )

    # Stream output file sequentially with zero random writes!
    out_path.parent.mkdir(parents=True, exist_ok=True)
    open_vols = [vp.open("rb") for vp in vol_paths]
    CHUNK = 8 * 1024 * 1024  # 8 MiB streaming chunk
    t_write = time.time()
    written_data = 0
    next_log_gb = 2
    try:
        with out_path.open("wb", buffering=CHUNK) as fout:
            fout.write(header)
            fout.write(b"\x00" * (ROMFS_FILEPARTITION_OFS - len(header)))

            cur_pos = 0
            for idx, (_dn, _fn, _nb, src, _eo, _so, data_off) in enumerate(all_file_nodes):
                if data_off > cur_pos:
                    fout.write(b"\x00" * (data_off - cur_pos))
                    cur_pos = data_off
                rem = src.size
                if rem > 0:
                    if src.disk_path is not None:
                        with src.disk_path.open("rb") as fin:
                            while rem > 0:
                                blk = fin.read(min(CHUNK, rem))
                                if not blk:
                                    raise IOError(f"Short read on {src.disk_path}")
                                fout.write(blk)
                                rem -= len(blk)
                    else:
                        vf = open_vols[src.vol_idx]
                        vf.seek(src.vol_abs_off)
                        while rem > 0:
                            blk = vf.read(min(CHUNK, rem))
                            if not blk:
                                raise IOError(f"Short read on volume {vol_paths[src.vol_idx]} @ {src.vol_abs_off}")
                            fout.write(blk)
                            rem -= len(blk)
                cur_pos += src.size
                written_data += src.size
                if written_data >= next_log_gb * 1024 * 1024 * 1024:
                    elapsed = max(0.01, time.time() - t_write)
                    mbps = written_data / 1024 / 1024 / elapsed
                    print(
                        f"  Streamed {written_data/1024/1024/1024:5.2f} / {file_part_size/1024/1024/1024:.2f} GB "
                        f"({idx+1:,}/{num_files:,} files, {mbps:.0f} MB/s)",
                        flush=True,
                    )
                    next_log_gb += 2

            # Align to dir_hash_ofs
            abs_cur = ROMFS_FILEPARTITION_OFS + cur_pos
            if dir_hash_ofs > abs_cur:
                fout.write(b"\x00" * (dir_hash_ofs - abs_cur))

            fout.write(dir_hash_bytes)
            fout.write(dir_tbl_buf)
            fout.write(file_hash_bytes)
            fout.write(file_tbl_buf)

            # Pad to exact IVFC 0x4000 block boundary
            end_pos = fout.tell()
            rem_ivfc = end_pos % IVFC_BLOCK_SIZE
            if rem_ivfc != 0:
                fout.write(b"\x00" * (IVFC_BLOCK_SIZE - rem_ivfc))
            final_size = fout.tell()
    finally:
        for vf in open_vols:
            vf.close()

    elapsed = max(0.01, time.time() - t_write)
    print(
        f"Wrote {out_path} ({final_size:,} bytes = {final_size/1024/1024/1024:.3f} GB) in {elapsed:.1f}s "
        f"({final_size/1024/1024/elapsed:.0f} MB/s)",
        flush=True,
    )
    return final_size


def verify_romfs_sentinels(romfs_path: Path, sentinels: list[str]) -> None:
    """Independently traverse Switch RomFS hash tables to verify critical files exist & are non-empty."""
    with romfs_path.open("rb") as f:
        hdr = f.read(0x50)
        (
            hdr_sz,
            dh_off, dh_sz,
            dt_off, dt_sz,
            fh_off, fh_sz,
            ft_off, ft_sz,
            data_off,
        ) = struct.unpack("<10Q", hdr)
        assert hdr_sz == 0x50
        f.seek(dh_off)
        dir_hash = struct.unpack(f"<{dh_sz // 4}I", f.read(dh_sz))
        f.seek(dt_off)
        dir_tbl = f.read(dt_sz)
        f.seek(fh_off)
        file_hash = struct.unpack(f"<{fh_sz // 4}I", f.read(fh_sz))
        f.seek(ft_off)
        file_tbl = f.read(ft_sz)

        dh_cnt = len(dir_hash)
        fh_cnt = len(file_hash)

        def find_dir(parent_off: int, seg: bytes) -> int:
            h = calc_path_hash(parent_off, seg) % dh_cnt
            off = dir_hash[h]
            while off != ROMFS_ENTRY_EMPTY:
                p, _sib, _ch, _ff, nxt, nlen = struct.unpack_from("<6I", dir_tbl, off)
                if p == parent_off and nlen == len(seg) and dir_tbl[off + 24 : off + 24 + nlen] == seg:
                    return off
                off = nxt
            return ROMFS_ENTRY_EMPTY

        def find_file(parent_off: int, seg: bytes) -> tuple[int, int] | None:
            h = calc_path_hash(parent_off, seg) % fh_cnt
            off = file_hash[h]
            while off != ROMFS_ENTRY_EMPTY:
                p, _sib, doff, dsz, nxt, nlen = struct.unpack_from("<2I2Q2I", file_tbl, off)
                if p == parent_off and nlen == len(seg) and file_tbl[off + 32 : off + 32 + nlen] == seg:
                    return data_off + doff, dsz
                off = nxt
            return None

        for path_str in sentinels:
            parts = path_str.strip("/").split("/")
            cur = 0
            for seg in parts[:-1]:
                cur = find_dir(cur, seg.encode("utf-8"))
                if cur == ROMFS_ENTRY_EMPTY:
                    raise AssertionError(f"RomFS verification FAILED: missing dir '{seg}' for '{path_str}'")
            res = find_file(cur, parts[-1].encode("utf-8"))
            if res is None or res[1] <= 0:
                raise AssertionError(f"RomFS verification FAILED: missing/empty file '{path_str}'")
            # Read first 4 bytes to confirm readable offset inside file
            f.seek(res[0])
            magic = f.read(4)
            assert len(magic) == min(4, res[1])
            print(f"  [VERIFIED] /{path_str} ({res[1]:,} bytes, magic={magic.hex()})", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="Build deduplicated All-in-One Switch RomFS v1 image.")
    ap.add_argument("--core-romfs", type=Path, required=True, help="Path to native-switch/romfs")
    ap.add_argument("--data-dir", type=Path, required=True, help="Path to RR3 data/*.romfs folder")
    ap.add_argument("--mods-dir", type=Path, required=True, help="Path to mods/{cars,tracks} folder")
    ap.add_argument("--apk-dir", type=Path, default=None, help="Optional supplemental apk/ folder")
    ap.add_argument("--depot-dir", type=Path, default=None, help="Optional supplemental static .depot/ folder")
    ap.add_argument("-o", "--out", type=Path, required=True, help="Output .romfs file path")
    args = ap.parse_args()

    sources, vol_paths = collect_all_sources(args.core_romfs, args.data_dir, args.mods_dir, args.apk_dir, args.depot_dir)
    write_switch_romfs(args.out, sources, vol_paths)
    verify_romfs_sentinels(
        args.out,
        [
            "libRealRacing3.so",
            "libc++_shared.so",
            "ui/splash_arakiw.png",
            "rr3data/files/.depot/langs.utf8",
            "rr3data/files/apk/res/asset_list_base.txt",
            "rr3data/files/.depot/Tracks/Tutorial/processed/low/tutorial.m3g",
            "rr3data/files/.depot/Tracks/Tutorial/processed/low/tutorial.pvs",
            "rr3data/files/.depot/Tracks/Menu/processed/menu_transition.banim",
            "rr3data/files/.depot/vehicles/2018_porsche_911_gt2_rs/2018_porsche_911_gt2_rs_a.m3g",
            "mods/cars/tidy_xiaomi_su7_ultra/mod.json",
            "mods/cars/tidy_xiaomi_su7_ultra/preview.png",
            "mods/tracks/ks_nordschleife_touristenfahrten/mod.json",
            "mods/tracks/ks_nordschleife_touristenfahrten/preview.png",
        ],
    )
    print("ALL SENTINELS VERIFIED OK!", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
