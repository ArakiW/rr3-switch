#!/usr/bin/env python3
"""Build the optional Nintendo Switch HD Vehicle Texture Pack (hd-vehicles.romfs).

Uses RealESRGAN_x2plus (FP16 DirectML on RTX 3080) + Microsoft DirectXTex texconv
to AI super-resolve all 547 vehicles' manufacturer badges, wheels/brake calipers,
cockpit interiors, and full body liveries into a single FAT32-safe RomFS volume
mounted at rr3hd:/ by native-switch v0.27.0+.
"""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor, Future
import hashlib
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

import numpy as np
import onnxruntime as ort
from PIL import Image

ROOT = pathlib.Path(r"e:\AI\RealRacing3-switch")
DEPOT_VEHICLES = ROOT / ".tools/emulators/ryubing-mcp-0.2.0/portable/sdcard/switch/rr3-native-rehost/data/loose/files/.depot/vehicles"
MODEL_FP16 = ROOT / ".tools/hd-upscale/RealESRGAN_x2plus_fp16.onnx"
TEXCONV = ROOT / ".tools/hd-upscale/texconv.exe"
BUILD_ROMFS = ROOT / ".tools/devkitPro/msys64/opt/devkitpro/tools/bin/build_romfs.exe"

STAGE_ROOT = ROOT / ".build/hd-vehicles-stage"
OUT_ROMFS = ROOT / ".build/hd-vehicles.romfs"
TMP_WORK = ROOT / ".build/hd-vehicles-tmp"

FAT32_LIMIT = 4_294_967_295  # 4 GiB - 1 byte


def classify_vehicle_texture(rel: pathlib.Path) -> tuple[str, int] | None:
    """Returns (category, target_max_dim) or None to skip."""
    n = rel.name.lower()
    if not n.endswith(".dxt.dds.z"):
        return None
    if "badge" in n:
        return ("badges", 2048)
    if "livery" in [p.lower() for p in rel.parts[:-1]] or "_ext" in n:
        return ("livery", 2048)
    if "_wheel." in n or ("_wheel_" in n and "blur" not in n):
        return ("wheel", 1024)
    if "_int." in n:
        return ("int", 2048)
    return None


def is_valid_z_dds(path: pathlib.Path) -> bool:
    try:
        raw = path.read_bytes()
        if len(raw) < 132:
            return False
        exp = struct.unpack_from("<I", raw)[0]
        dec = zlib.decompress(raw[4:])
        return len(dec) == exp and dec[:4] == b"DDS "
    except Exception:
        return False


def decode_z_dds_to_array(src_z: pathlib.Path, scratch_dir: pathlib.Path, wid: int):
    raw = src_z.read_bytes()
    if len(raw) < 132:
        return None
    exp = struct.unpack_from("<I", raw)[0]
    dds = zlib.decompress(raw[4:])
    if len(dds) != exp or dds[:4] != b"DDS ":
        return None
    h, w = struct.unpack_from("<II", dds, 12)
    fourcc = dds[84:88]
    if fourcc not in (b"DXT1", b"DXT5"):
        return None
    if w < 64 or h < 64 or (w & (w - 1)) != 0 or (h & (h - 1)) != 0:
        return None
    tmp_dds = scratch_dir / f"dec_{wid}_{threading.get_ident()}.dds"
    tmp_dds.write_bytes(dds)
    with Image.open(tmp_dds) as im:
        arr = np.array(im.convert("RGBA"))
    return w, h, fourcc, arr, raw


def encode_array_to_z_dds(arr: np.ndarray, fmt: str, dst_z: pathlib.Path,
                          scratch_dir: pathlib.Path, job_id: int,
                          dup_targets: list[pathlib.Path]) -> int:
    tid = threading.get_ident()
    sub = scratch_dir / f"enc_{tid}_{job_id}"
    sub.mkdir(parents=True, exist_ok=True)
    png_path = sub / "tex.png"
    dds_path = sub / "tex.dds"
    try:
        mode = "RGBA" if fmt == "DXT5" else "RGB"
        Image.fromarray(arr, mode).save(png_path, compress_level=1)
        r = subprocess.run(
            [str(TEXCONV), "-f", fmt, "-m", "0", "-if", "FANT", "-ft", "dds", "-y", "-nologo",
             "-o", str(sub), str(png_path)],
            capture_output=True,
        )
        if r.returncode != 0 or not dds_path.exists():
            raise RuntimeError(f"texconv failed ({r.returncode}): {r.stderr.decode('latin1', errors='replace')[-200:]}")
        dds_bytes = dds_path.read_bytes()
        # Use zlib level 9 to keep the combined 547-car RomFS cleanly under FAT32 4 GiB!
        z_bytes = struct.pack("<I", len(dds_bytes)) + zlib.compress(dds_bytes, 9)
        for target in [dst_z, *dup_targets]:
            target.parent.mkdir(parents=True, exist_ok=True)
            tmp_out = target.with_suffix(target.suffix + ".tmp")
            tmp_out.write_bytes(z_bytes)
            os.replace(tmp_out, target)
        return len(z_bytes) * (1 + len(dup_targets))
    finally:
        shutil.rmtree(sub, ignore_errors=True)


class DirectMLUpscaler:
    def __init__(self, model_path: pathlib.Path):
        opts = ort.SessionOptions()
        opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
        opts.log_severity_level = 3
        self.sess = ort.InferenceSession(
            str(model_path), sess_options=opts,
            providers=["DmlExecutionProvider", "CPUExecutionProvider"],
        )
        self.inp = self.sess.get_inputs()[0].name
        self.out = self.sess.get_outputs()[0].name
        # Pre-warm the exact static tile shapes we use so DirectML compiles once!
        for sz in (256, 512, 528):
            dummy = np.zeros((1, 3, sz, sz), dtype=np.float32)
            _ = self.sess.run([self.out], {self.inp: dummy})

    def _run_exact(self, patch_rgb: np.ndarray) -> np.ndarray:
        t = np.transpose(patch_rgb.astype(np.float32) * (1.0 / 255.0), (2, 0, 1))[None, ...]
        res = self.sess.run([self.out], {self.inp: t})[0][0]
        return np.clip(np.transpose(res, (1, 2, 0)) * 255.0 + 0.5, 0, 255).astype(np.uint8)

    def upscale_rgb_2x(self, arr_rgb: np.ndarray) -> np.ndarray:
        h, w, _ = arr_rgb.shape
        if h == w and h in (256, 512):
            return self._run_exact(arr_rgb)
        if h <= 512 and w <= 512:
            # Pad small non-square to 512x512 so DirectML reuses the precompiled 512x512 graph!
            pad_h = 512 - h
            pad_w = 512 - w
            padded = np.pad(arr_rgb, ((0, pad_h), (0, pad_w), (0, 0)), mode="edge")
            out = self._run_exact(padded)
            return out[: h * 2, : w * 2]
        # 1024x1024 (or larger): 512x512 tiles with 16px reflect overlap -> ALWAYS exact 528x528!
        tile = 512
        pad = 16
        out = np.empty((h * 2, w * 2, 3), dtype=np.uint8)
        for y in range(0, h, tile):
            for x in range(0, w, tile):
                y0, y1 = y, min(y + tile, h)
                x0, x1 = x, min(x + tile, w)
                # Build exact 528x528 window with edge padding around [y0:y1, x0:x1]
                py0, py1 = y0 - pad, y1 + pad
                px0, px1 = x0 - pad, x1 + pad
                sy0, sy1 = max(0, py0), min(h, py1)
                sx0, sx1 = max(0, px0), min(w, px1)
                sub = arr_rgb[sy0:sy1, sx0:sx1]
                top = sy0 - py0
                left = sx0 - px0
                bot = py1 - sy1
                right = px1 - sx1
                # Ensure exact 528x528 if tile < 512
                cur_h = (sy1 - sy0) + top + bot
                cur_w = (sx1 - sx0) + left + right
                if cur_h < 528:
                    bot += (528 - cur_h)
                if cur_w < 528:
                    right += (528 - cur_w)
                if top or bot or left or right:
                    sub = np.pad(sub, ((top, bot), (left, right), (0, 0)), mode="edge")
                # Clip to exact 528x528 (handles interior tiles which have pad on both sides = 544 -> use 8px each side!)
                if sub.shape[0] > 528 or sub.shape[1] > 528:
                    # Interior: shift pad to 8px per side => 512 + 16 = 528 exact!
                    pad_half = 8
                    py0, py1 = y0 - pad_half, y1 + pad_half
                    px0, px1 = x0 - pad_half, x1 + pad_half
                    sy0, sy1 = max(0, py0), min(h, py1)
                    sx0, sx1 = max(0, px0), min(w, px1)
                    sub = arr_rgb[sy0:sy1, sx0:sx1]
                    top = sy0 - py0
                    left = sx0 - px0
                    bot = max(0, 528 - ((sy1 - sy0) + top))
                    right = max(0, 528 - ((sx1 - sx0) + left))
                    if top or bot or left or right:
                        sub = np.pad(sub, ((top, bot), (left, right), (0, 0)), mode="edge")
                    sub = sub[:528, :528]
                    oy0, ox0 = pad_half * 2, pad_half * 2
                else:
                    oy0, ox0 = (y0 - py0) * 2, (x0 - px0) * 2
                res = self._run_exact(sub)
                out[y0 * 2 : y1 * 2, x0 * 2 : x1 * 2] = res[oy0 : oy0 + (y1 - y0) * 2, ox0 : ox0 + (x1 - x0) * 2]
        return out


def main():
    t_start = time.time()
    STAGE_ROOT.mkdir(parents=True, exist_ok=True)
    if TMP_WORK.exists():
        shutil.rmtree(TMP_WORK, ignore_errors=True)
    TMP_WORK.mkdir(parents=True, exist_ok=True)

    # 1. Discover and group by SHA-256 for deduplication (badges -> wheel -> int -> livery)
    cat_order = {"badges": 0, "wheel": 1, "int": 2, "livery": 3}
    all_entries = []
    for f in sorted(DEPOT_VEHICLES.rglob("*.dxt.dds.z")):
        rel = f.relative_to(DEPOT_VEHICLES)
        cls = classify_vehicle_texture(rel)
        if cls is None:
            continue
        cat, max_dim = cls
        all_entries.append((cat_order[cat], cat, max_dim, f, rel))
    all_entries.sort(key=lambda x: (x[0], str(x[4])))
    print(f"Discovered {len(all_entries)} target vehicle textures across all 547 cars.", flush=True)

    # Deduplicate by (cat, sha256)
    unique_jobs = []
    hash_to_idx: dict[tuple[str, str], int] = {}
    already_done = 0
    existing_bytes = 0
    for _ord, cat, max_dim, src_f, rel in all_entries:
        dst_z = STAGE_ROOT / "files/.depot/vehicles" / rel
        if dst_z.exists() and dst_z.stat().st_size > 256:
            already_done += 1
            existing_bytes += dst_z.stat().st_size
            continue
        h = hashlib.sha256(src_f.read_bytes()).hexdigest()
        key = (cat, h)
        if key in hash_to_idx:
            unique_jobs[hash_to_idx[key]]["dups"].append(dst_z)
        else:
            hash_to_idx[key] = len(unique_jobs)
            unique_jobs.append({
                "cat": cat,
                "max_dim": max_dim,
                "src": src_f,
                "rel": rel,
                "dst": dst_z,
                "dups": [],
            })

    total_files_todo = sum(1 + len(j["dups"]) for j in unique_jobs)
    print(
        f"Already staged: {already_done} files ({existing_bytes/1048576:.1f} MiB) | "
        f"Pending: {len(unique_jobs)} unique GPU jobs ({total_files_todo} total files).",
        flush=True,
    )

    upscaler = DirectMLUpscaler(MODEL_FP16)
    print(f"DirectML FP16 upscaler ready ({time.time() - t_start:.1f}s warmup).", flush=True)

    enc_pool = ThreadPoolExecutor(max_workers=8)
    inflight: list[Future] = []
    staged_bytes = existing_bytes
    done_unique = 0
    done_files = already_done
    skipped = 0
    errors = 0
    t_gpu_start = time.time()

    def drain_completed(wait_all=False):
        nonlocal staged_bytes, errors
        keep = []
        for fut in inflight:
            if wait_all or fut.done():
                try:
                    staged_bytes += fut.result()
                except Exception as e:
                    errors += 1
                    print(f"  ENCODE ERROR: {e}", flush=True)
            else:
                keep.append(fut)
        inflight[:] = keep

    for idx, job in enumerate(unique_jobs):
        cat = job["cat"]
        max_dim = job["max_dim"]
        dec = decode_z_dds_to_array(job["src"], TMP_WORK, idx)
        if dec is None:
            skipped += 1
            continue
        w, h, fourcc, arr, _raw = dec
        if max(w, h) >= max_dim:
            skipped += 1
            continue

        # Badges <= 256 get TWO 2x passes (256 -> 512 -> 1024) for 16x pixels!
        passes = 2 if (cat == "badges" and max(w, h) <= 256) else 1
        rgb = arr[:, :, :3]
        alpha = arr[:, :, 3] if fourcc == b"DXT5" else None
        for _p in range(passes):
            if max(rgb.shape[0], rgb.shape[1]) >= max_dim:
                break
            rgb = upscaler.upscale_rgb_2x(rgb)
            if alpha is not None:
                a3 = np.stack([alpha, alpha, alpha], axis=-1)
                alpha = upscaler.upscale_rgb_2x(a3)[:, :, 0]

        out_arr = np.dstack([rgb, alpha]) if alpha is not None else rgb
        fmt = "DXT5" if fourcc == b"DXT5" else "DXT1"

        # Backpressure so RAM stays bounded while GPU stays 100% fed
        while len(inflight) >= 12:
            drain_completed(wait_all=False)
            if len(inflight) >= 12:
                time.sleep(0.05)

        inflight.append(enc_pool.submit(
            encode_array_to_z_dds, out_arr, fmt, job["dst"], TMP_WORK, idx, job["dups"]
        ))
        done_unique += 1
        done_files += 1 + len(job["dups"])

        if done_unique % 100 == 0 or done_unique == len(unique_jobs):
            drain_completed(wait_all=False)
            el = time.time() - t_gpu_start
            rate = done_unique / max(el, 0.1)
            rem = (len(unique_jobs) - done_unique) / max(rate, 1e-6)
            print(
                f"[{done_unique:4d}/{len(unique_jobs)}] cat={cat:6s} files={done_files:4d} "
                f"rate={rate:.2f}/s elapsed={el/60:.1f}m ETA={rem/60:.1f}m "
                f"staged={staged_bytes/1073741824:.2f} GiB errs={errors}",
                flush=True,
            )

    drain_completed(wait_all=True)
    enc_pool.shutdown(wait=True)
    shutil.rmtree(TMP_WORK, ignore_errors=True)

    # Recount exact staged files & bytes
    staged_list = list((STAGE_ROOT / "files/.depot/vehicles").rglob("*.dxt.dds.z"))
    exact_bytes = sum(p.stat().st_size for p in staged_list)
    print(
        f"Upscaling complete: {len(staged_list)} HD vehicle textures ({exact_bytes:,} B = "
        f"{exact_bytes/1073741824:.2f} GiB), skipped={skipped}, errors={errors}.",
        flush=True,
    )

    # IMPORTANT: build_romfs.exe on Windows (MinGW/LLP64) uses 32-bit signed long
    # fseek/ftell, so any single RomFS image >= 2 GiB (0x80000000) gets truncated
    # and fails libnx romfsMountFromFsdev with 0x1559 (LibnxError_IoError).
    # Keep every RomFS volume strictly <= 1.85 GiB (matching all 7 base volumes).
    MAX_VOL_BYTES = int(1.85 * 1024 * 1024 * 1024)

    def verify_romfs(romfs_path: Path) -> int:
        sz = romfs_path.stat().st_size
        with romfs_path.open("rb") as rf:
            hdr = struct.unpack("<10Q", rf.read(80))
        table_end = hdr[7] + hdr[8]
        if sz != table_end or sz >= 2 * 1024 * 1024 * 1024:
            raise RuntimeError(
                f"RomFS integrity check failed for {romfs_path}: "
                f"size={sz:,} tableEnd={table_end:,} (<2GiB={sz < 2*1024**3})"
            )
        return sz

    t_pack = time.time()
    if exact_bytes <= MAX_VOL_BYTES:
        print(f"Packing single RomFS -> {OUT_ROMFS} ...", flush=True)
        subprocess.run([str(BUILD_ROMFS), str(STAGE_ROOT), str(OUT_ROMFS)], check=True)
        romfs_sz = verify_romfs(OUT_ROMFS)
        print(
            f"DONE! {OUT_ROMFS} = {romfs_sz:,} bytes ({romfs_sz/1073741824:.2f} GiB) | "
            f"OK (<2GiB) | pack={time.time()-t_pack:.1f}s | total={(time.time()-t_start)/60:.1f}m",
            flush=True,
        )
    else:
        veh_root = STAGE_ROOT / "files/.depot/vehicles"
        veh_dirs = sorted(p for p in veh_root.iterdir() if p.is_dir())
        buckets: list[list[Path]] = []
        cur_bucket: list[Path] = []
        cur_bytes = 0
        for vd in veh_dirs:
            dsz = sum(f.stat().st_size for f in vd.rglob("*") if f.is_file())
            if cur_bucket and cur_bytes + dsz > MAX_VOL_BYTES:
                buckets.append(cur_bucket)
                cur_bucket = []
                cur_bytes = 0
            cur_bucket.append(vd)
            cur_bytes += dsz
        if cur_bucket:
            buckets.append(cur_bucket)

        print(f"Splitting {len(veh_dirs)} vehicle dirs into {len(buckets)} <2GiB RomFS volumes...", flush=True)
        total_romfs = 0
        for idx, bdirs in enumerate(buckets, start=1):
            vol_stage = REPO / f".build/hd-vehicles-part{idx}-stage"
            if vol_stage.exists():
                shutil.rmtree(vol_stage)
            dst_veh = vol_stage / "files/.depot/vehicles"
            dst_veh.mkdir(parents=True, exist_ok=True)
            for vd in bdirs:
                dst_vd = dst_veh / vd.name
                for root_s, _, files_s in os.walk(vd):
                    rel_r = Path(root_s).relative_to(vd)
                    (dst_vd / rel_r).mkdir(parents=True, exist_ok=True)
                    for fn in files_s:
                        os.link(Path(root_s) / fn, dst_vd / rel_r / fn)
            vol_out = REPO / f".build/hd-vehicles-{idx}.romfs"
            subprocess.run([str(BUILD_ROMFS), str(vol_stage), str(vol_out)], check=True)
            vsz = verify_romfs(vol_out)
            total_romfs += vsz
            shutil.rmtree(vol_stage, ignore_errors=True)
            print(
                f"  Volume {idx}: {vol_out.name} = {vsz:,} bytes ({vsz/1073741824:.2f} GiB, "
                f"{len(bdirs)} dirs) [VERIFIED diff=0, <2GiB]",
                flush=True,
            )
        print(
            f"DONE! {len(buckets)} HD volumes total={total_romfs:,} bytes ({total_romfs/1073741824:.2f} GiB) | "
            f"pack={time.time()-t_pack:.1f}s | total={(time.time()-t_start)/60:.1f}m",
            flush=True,
        )


if __name__ == "__main__":
    main()
