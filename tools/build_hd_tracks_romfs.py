#!/usr/bin/env python3
"""Build the optional Nintendo Switch HD Tracks Texture Pack (hd-tracks.romfs).

Uses RealESRGAN_x2plus (FP16 DirectML on RTX 3080) + DirectXTex texconv (-bc x)
to AI super-resolve diffuse visual textures across all 33 RR3 tracks + Common/
(catchfences, galvanized metal railings, Armco guardrails, barriers, tire walls,
grandstands, pit buildings, sponsor signs & billboards) while strictly skipping
lightmaps, shadow maps, normal/spec/reflection masks, skies, and detail noise.

Mounted automatically at rr3hdt:/ by native-switch v0.29.1+.
"""

from __future__ import annotations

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

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import rr3_m3g_io as _m3g_io

ROOT = pathlib.Path(r"e:\AI\RealRacing3-switch")
DEPOT_TRACKS = ROOT / ".tools/emulators/ryubing-mcp-0.2.0/portable/sdcard/switch/rr3-native-rehost/data/loose/files/.depot/Tracks"
MODEL_FP16 = ROOT / ".tools/hd-upscale/RealESRGAN_x2plus_fp16.onnx"
TEXCONV = ROOT / ".tools/hd-upscale/texconv.exe"
BUILD_ROMFS = ROOT / ".tools/devkitPro/msys64/opt/devkitpro/tools/bin/build_romfs.exe"

STAGE_ROOT = ROOT / ".build/hd-tracks-stage"
OUT_ROMFS = ROOT / ".build/hd-tracks.romfs"
TMP_WORK = ROOT / ".build/hd-tracks-tmp"

MAX_VOL_BYTES = int(1.85 * 1024 * 1024 * 1024)

SKIP_SUBSTRINGS = (
    "lightmap", "_lm", "shadow", "_sha", "_norm", "_normal", "_nrm", "_bump",
    "_spec", "_refl", "_rough", "_mask", "_alpha", "cubemap", "hemi",
    "reflection", "sky", "cloud", "detail", "dirt", "skid", "flare", "glow",
    "corona", "env", "lut", "fog",
)


def classify_track_texture(rel: pathlib.Path) -> tuple[str, int] | None:
    """Returns (category, target_max_dim) or None to skip."""
    n = rel.name.lower()
    if not n.endswith(".dxt.dds.z"):
        return None
    rl = str(rel).lower()
    if any(k in rl for k in SKIP_SUBSTRINGS):
        return None
    if any(k in rl for k in ("fence", "rail", "armco", "barrier", "guard", "wall", "post")):
        return ("metal", 2048)
    if any(k in rl for k in ("grandstand", "pit", "podium", "bridge", "tower", "sign", "logo", "board", "banner")):
        return ("arch", 2048)
    return ("world", 2048)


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
    if w < 64 or h < 64 or w > 1024 or h > 1024:
        return None
    if (w & (w - 1)) != 0 or (h & (h - 1)) != 0:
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
        src_im = Image.fromarray(arr, mode)
        src_im.save(png_path, compress_level=1)
        r = subprocess.run(
            [str(TEXCONV), "-f", fmt, "-bc", "x", "-m", "0", "-if", "FANT",
             "-ft", "dds", "-y", "-nologo", "-o", str(sub), str(png_path)],
            capture_output=True,
        )
        if r.returncode != 0 or not dds_path.exists():
            raise RuntimeError(f"texconv failed ({r.returncode}): {r.stderr.decode('latin1', errors='replace')[-200:]}")
        dds_bytes = dds_path.read_bytes()
        if fmt == "DXT1":
            dds_bytes = _m3g_io._neutralize_dxt1_grey_blocks(dds_bytes, src_im)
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
    t_start = time.time()
    STAGE_ROOT.mkdir(parents=True, exist_ok=True)
    if TMP_WORK.exists():
        shutil.rmtree(TMP_WORK, ignore_errors=True)
    TMP_WORK.mkdir(parents=True, exist_ok=True)

    cat_order = {"metal": 0, "arch": 1, "world": 2}
    all_entries = []
    for f in sorted(DEPOT_TRACKS.rglob("*.dxt.dds.z")):
        rel = f.relative_to(DEPOT_TRACKS)
        cls = classify_track_texture(rel)
        if cls is None:
            continue
        cat, max_dim = cls
        all_entries.append((cat_order[cat], cat, max_dim, f, rel))
    all_entries.sort(key=lambda x: (x[0], str(x[4])))
    print(f"Discovered {len(all_entries)} candidate track diffuse textures across all 33 tracks.", flush=True)

    unique_jobs = []
    hash_to_idx: dict[str, int] = {}
    already_done = 0
    existing_bytes = 0
    for _ord, cat, max_dim, src_f, rel in all_entries:
        dst_z = STAGE_ROOT / "files/.depot/Tracks" / rel
        if dst_z.exists() and dst_z.stat().st_size > 256:
            already_done += 1
            existing_bytes += dst_z.stat().st_size
            continue
        h = hashlib.sha256(src_f.read_bytes()).hexdigest()
        if h in hash_to_idx:
            unique_jobs[hash_to_idx[h]]["dups"].append(dst_z)
        else:
            hash_to_idx[h] = len(unique_jobs)
            unique_jobs.append({
                "cat": cat, "max_dim": max_dim,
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
            rgb = upscaler.upscale_rgb_2x(arr[:, :, :3])
            alpha = None
            if fourcc == b"DXT5":
                # Lanczos preserves crisp chain-link fence & foliage alpha cutouts without RealESRGAN ringing
                a_im = Image.fromarray(arr[:, :, 3], mode="L").resize(
                    (w * 2, h * 2), Image.Resampling.LANCZOS
                )
                alpha = np.asarray(a_im, dtype=np.uint8)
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

            if done_unique % 150 == 0 or done_unique == len(unique_jobs):
                drain(wait_all=False)
                el = time.time() - t_gpu_start
                rate = done_unique / max(el, 0.1)
                rem = (len(unique_jobs) - done_unique) / max(rate, 1e-6)
                print(
                    f"[{done_unique:4d}/{len(unique_jobs)}] cat={job['cat']:5s} files={done_files:4d} "
                    f"rate={rate:.2f}/s elapsed={el/60:.1f}m ETA={rem/60:.1f}m "
                    f"staged={staged_bytes/1048576:.1f} MiB errs={errors}",
                    flush=True,
                )

        drain(wait_all=True)
        enc_pool.shutdown(wait=True)

    shutil.rmtree(TMP_WORK, ignore_errors=True)
    staged_list = list((STAGE_ROOT / "files/.depot/Tracks").rglob("*.dxt.dds.z"))
    exact_bytes = sum(p.stat().st_size for p in staged_list)
    print(f"Staged HD tracks total: {len(staged_list)} files ({exact_bytes/1048576:.1f} MiB)", flush=True)

    t_pack = time.time()
    if exact_bytes <= MAX_VOL_BYTES:
        subprocess.run([str(BUILD_ROMFS), str(STAGE_ROOT), str(OUT_ROMFS)], check=True)
        rsz = verify_romfs(OUT_ROMFS)
        print(
            f"DONE! {OUT_ROMFS} = {rsz:,} bytes ({rsz/1048576:.1f} MiB) [VERIFIED <2GiB] "
            f"| pack={time.time()-t_pack:.1f}s | total={(time.time()-t_start)/60:.1f}m",
            flush=True,
        )
    else:
        # Auto-split into <1.85 GiB volumes by track folder if ever needed
        tr_root = STAGE_ROOT / "files/.depot/Tracks"
        tr_dirs = sorted(p for p in tr_root.iterdir() if p.is_dir())
        buckets: list[list[pathlib.Path]] = []
        cur: list[pathlib.Path] = []
        cur_b = 0
        for td in tr_dirs:
            dsz = sum(f.stat().st_size for f in td.rglob("*") if f.is_file())
            if cur and cur_b + dsz > MAX_VOL_BYTES:
                buckets.append(cur)
                cur = []
                cur_b = 0
            cur.append(td)
            cur_b += dsz
        if cur:
            buckets.append(cur)
        for bi, bdirs in enumerate(buckets, start=1):
            vstage = ROOT / f".build/hd-tracks-part{bi}-stage"
            if vstage.exists():
                shutil.rmtree(vstage)
            dst_tr = vstage / "files/.depot/Tracks"
            dst_tr.mkdir(parents=True, exist_ok=True)
            for td in bdirs:
                dst_td = dst_tr / td.name
                for rs, _, fs in os.walk(td):
                    rr = pathlib.Path(rs).relative_to(td)
                    (dst_td / rr).mkdir(parents=True, exist_ok=True)
                    for fn in fs:
                        os.link(pathlib.Path(rs) / fn, dst_td / rr / fn)
            vout = ROOT / f".build/hd-tracks-{bi}.romfs"
            subprocess.run([str(BUILD_ROMFS), str(vstage), str(vout)], check=True)
            vsz = verify_romfs(vout)
            shutil.rmtree(vstage, ignore_errors=True)
            print(f"  Volume {bi}: {vout.name} = {vsz/1048576:.1f} MiB [VERIFIED <2GiB]", flush=True)


if __name__ == "__main__":
    main()
