#!/usr/bin/env python3
"""Build the Nintendo Switch HD Vehicle Texture Pack V2 Patch (hd-vehicles-patch.romfs).

Additive high-priority RomFS volume mounted FIRST at rr3hdp:/ by native-switch v0.29.1+.
Upgrades everything skipped by v0.27.0's hd-vehicles-1/2.romfs across all 547 cars:
  - _cab.dxt.dds.z    (512 -> 1024, chase-cam rollcage & cabin interior)
  - _misc.dxt.dds.z   (512 -> 1024, metal chassis struts, exhausts, grilles, calipers)
  - _lights.dxt.dds.z (512 -> 1024, headlight & taillight optics)
  - _sw.dxt.dds.z     (512 -> 1024, cockpit steering wheel & controls)
Optionally (--hero-4k), also 4x AI super-resolves 1024 -> 4096 hero motorsport liveries
(NASCAR & F1 Academy) with perceptual BC1 encoding (-bc x) for razor-sharp rear badges
and sponsor decals (e.g., Camry M&M's beans & Toyota emblem).
"""

from __future__ import annotations

import argparse
from concurrent.futures import Future, ThreadPoolExecutor
import hashlib
import os
import pathlib
import shutil
import struct
import subprocess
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

STAGE_ROOT = ROOT / ".build/hd-vehicles-patch-stage"
OUT_ROMFS = ROOT / ".build/hd-vehicles-patch.romfs"
TMP_WORK = ROOT / ".build/hd-vehicles-patch-tmp"

MAX_VOL_BYTES = int(1.85 * 1024 * 1024 * 1024)


def classify_patch_texture(rel: pathlib.Path, hero_4k: bool) -> tuple[str, int, int] | None:
    """Returns (category, target_max_dim, passes) or None to skip."""
    n = rel.name.lower()
    if not n.endswith(".dxt.dds.z"):
        return None
    if "_cab." in n or "_cab_" in n:
        return ("cab", 1024, 1)
    if "_misc." in n or "_misc_" in n:
        return ("misc", 1024, 1)
    if "_lights." in n or "_lights_" in n:
        return ("lights", 1024, 1)
    if "_sw." in n:
        return ("sw", 1024, 1)
    if hero_4k and len(rel.parts) >= 2:
        car = rel.parts[0].lower()
        is_hero = ("2019" in car and "nascar" in car) or ("f1_academy" in car)
        if is_hero and ("_ext" in n or "livery" in [p.lower() for p in rel.parts[:-1]]):
            return ("hero4k", 4096, 2)
    return None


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
    try:
        with Image.open(tmp_dds) as im:
            arr = np.array(im.convert("RGBA"))
    finally:
        tmp_dds.unlink(missing_ok=True)
    return w, h, fourcc, arr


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
            [str(TEXCONV), "-f", fmt, "-bc", "x", "-m", "0", "-if", "FANT",
             "-ft", "dds", "-y", "-nologo", "-o", str(sub), str(png_path)],
            capture_output=True,
        )
        if r.returncode != 0 or not dds_path.exists():
            raise RuntimeError(f"texconv failed ({r.returncode}): {r.stderr.decode('latin1', errors='replace')[-200:]}")
        dds_bytes = dds_path.read_bytes()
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
            padded = np.pad(arr_rgb, ((0, 512 - h), (0, 512 - w), (0, 0)), mode="edge")
            out = self._run_exact(padded)
            return out[: h * 2, : w * 2]
        tile = 512
        pad = 16
        out = np.empty((h * 2, w * 2, 3), dtype=np.uint8)
        for y in range(0, h, tile):
            for x in range(0, w, tile):
                y0, y1 = y, min(y + tile, h)
                x0, x1 = x, min(x + tile, w)
                py0, py1 = y0 - pad, y1 + pad
                px0, px1 = x0 - pad, x1 + pad
                sy0, sy1 = max(0, py0), min(h, py1)
                sx0, sx1 = max(0, px0), min(w, px1)
                sub = arr_rgb[sy0:sy1, sx0:sx1]
                top, left = sy0 - py0, sx0 - px0
                bot, right = py1 - sy1, px1 - sx1
                cur_h = (sy1 - sy0) + top + bot
                cur_w = (sx1 - sx0) + left + right
                if cur_h < 528:
                    bot += 528 - cur_h
                if cur_w < 528:
                    right += 528 - cur_w
                if top or bot or left or right:
                    sub = np.pad(sub, ((top, bot), (left, right), (0, 0)), mode="edge")
                if sub.shape[0] > 528 or sub.shape[1] > 528:
                    pad_half = 8
                    py0, py1 = y0 - pad_half, y1 + pad_half
                    px0, px1 = x0 - pad_half, x1 + pad_half
                    sy0, sy1 = max(0, py0), min(h, py1)
                    sx0, sx1 = max(0, px0), min(w, px1)
                    sub = arr_rgb[sy0:sy1, sx0:sx1]
                    top, left = sy0 - py0, sx0 - px0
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


def verify_romfs(romfs_path: pathlib.Path) -> int:
    sz = romfs_path.stat().st_size
    with romfs_path.open("rb") as rf:
        hdr = struct.unpack("<10Q", rf.read(80))
    table_end = hdr[7] + hdr[8]
    if sz != table_end or sz >= 2 * 1024 * 1024 * 1024:
        raise RuntimeError(
            f"RomFS integrity check failed for {romfs_path}: size={sz:,} tableEnd={table_end:,}"
        )
    return sz


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--hero-4k", action="store_true", help="Also 4x upscale 2019-2023 NASCAR & F1 Academy liveries to 4096x4096")
    parser.add_argument("--only-camry-4k-test", action="store_true", help="Quickly emit only 2019 Camry #18 4K test texture to loose staging")
    args = parser.parse_args()

    t_start = time.time()
    STAGE_ROOT.mkdir(parents=True, exist_ok=True)
    if TMP_WORK.exists():
        shutil.rmtree(TMP_WORK, ignore_errors=True)
    TMP_WORK.mkdir(parents=True, exist_ok=True)

    if args.only_camry_4k_test:
        rel = pathlib.Path(r"2019_toyota_camry_nascar\livery\2019_toyota_camry_nascar_ext_18_m&ms.dxt.dds.z")
        src = DEPOT_VEHICLES / rel
        upscaler = DirectMLUpscaler(MODEL_FP16)
        w, h, fcc, arr = decode_z_dds_to_array(src, TMP_WORK, 0)
        rgb = upscaler.upscale_rgb_2x(upscaler.upscale_rgb_2x(arr[:, :, :3]))
        dst = ROOT / ".build/camry4k-test/files/.depot/vehicles" / rel
        nb = encode_array_to_z_dds(rgb, "DXT1", dst, TMP_WORK, 0, [])
        shutil.rmtree(TMP_WORK, ignore_errors=True)
        print(f"4K test texture written: {dst} ({rgb.shape[1]}x{rgb.shape[0]}, z={nb:,} B)", flush=True)
        return

    cat_order = {"cab": 0, "misc": 1, "lights": 2, "sw": 3, "hero4k": 4}
    all_entries = []
    for f in sorted(DEPOT_VEHICLES.rglob("*.dxt.dds.z")):
        rel = f.relative_to(DEPOT_VEHICLES)
        cls = classify_patch_texture(rel, hero_4k=args.hero_4k)
        if cls is None:
            continue
        cat, max_dim, passes = cls
        all_entries.append((cat_order[cat], cat, max_dim, passes, f, rel))
    all_entries.sort(key=lambda x: (x[0], str(x[5])))
    print(f"Discovered {len(all_entries)} V2 patch vehicle textures (hero_4k={args.hero_4k}).", flush=True)

    unique_jobs = []
    hash_to_idx: dict[tuple[str, str], int] = {}
    already_done = 0
    existing_bytes = 0
    for _ord, cat, max_dim, passes, src_f, rel in all_entries:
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
                "cat": cat, "max_dim": max_dim, "passes": passes,
                "src": src_f, "rel": rel, "dst": dst_z, "dups": [],
            })

    total_files_todo = sum(1 + len(j["dups"]) for j in unique_jobs)
    print(
        f"Already staged: {already_done} ({existing_bytes/1048576:.1f} MiB) | "
        f"Pending: {len(unique_jobs)} unique GPU jobs ({total_files_todo} total files).",
        flush=True,
    )

    if unique_jobs:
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

        def drain(wait_all=False):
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
            dec = decode_z_dds_to_array(job["src"], TMP_WORK, idx)
            if dec is None:
                skipped += 1
                continue
            w, h, fourcc, arr = dec
            if max(w, h) >= job["max_dim"]:
                skipped += 1
                continue
            rgb = arr[:, :, :3]
            alpha = arr[:, :, 3] if fourcc == b"DXT5" else None
            for _p in range(job["passes"]):
                if max(rgb.shape[0], rgb.shape[1]) >= job["max_dim"]:
                    break
                rgb = upscaler.upscale_rgb_2x(rgb)
                if alpha is not None:
                    a3 = np.stack([alpha, alpha, alpha], axis=-1)
                    alpha = upscaler.upscale_rgb_2x(a3)[:, :, 0]
            out_arr = np.dstack([rgb, alpha]) if alpha is not None else rgb
            fmt = "DXT5" if fourcc == b"DXT5" else "DXT1"

            while len(inflight) >= 12:
                drain(wait_all=False)
                if len(inflight) >= 12:
                    time.sleep(0.05)

            inflight.append(enc_pool.submit(
                encode_array_to_z_dds, out_arr, fmt, job["dst"], TMP_WORK, idx, job["dups"]
            ))
            done_unique += 1
            done_files += 1 + len(job["dups"])

            if done_unique % 100 == 0 or done_unique == len(unique_jobs):
                drain(wait_all=False)
                el = time.time() - t_gpu_start
                rate = done_unique / max(el, 0.1)
                rem = (len(unique_jobs) - done_unique) / max(rate, 1e-6)
                print(
                    f"[{done_unique:4d}/{len(unique_jobs)}] cat={job['cat']:6s} files={done_files:4d} "
                    f"rate={rate:.2f}/s elapsed={el/60:.1f}m ETA={rem/60:.1f}m "
                    f"staged={staged_bytes/1048576:.1f} MiB errs={errors}",
                    flush=True,
                )

        drain(wait_all=True)
        enc_pool.shutdown(wait=True)

    shutil.rmtree(TMP_WORK, ignore_errors=True)
    staged_list = list((STAGE_ROOT / "files/.depot/vehicles").rglob("*.dxt.dds.z"))
    exact_bytes = sum(p.stat().st_size for p in staged_list)
    print(f"Staged V2 patch total: {len(staged_list)} files ({exact_bytes/1048576:.1f} MiB)", flush=True)
    if exact_bytes > MAX_VOL_BYTES:
        raise RuntimeError(f"Patch volume exceeds 1.85 GiB Windows build_romfs limit ({exact_bytes:,} B)")

    t_pack = time.time()
    subprocess.run([str(BUILD_ROMFS), str(STAGE_ROOT), str(OUT_ROMFS)], check=True)
    rsz = verify_romfs(OUT_ROMFS)
    print(
        f"DONE! {OUT_ROMFS} = {rsz:,} bytes ({rsz/1048576:.1f} MiB) [VERIFIED <2GiB] "
        f"| pack={time.time()-t_pack:.1f}s | total={(time.time()-t_start)/60:.1f}m",
        flush=True,
    )


if __name__ == "__main__":
    main()
