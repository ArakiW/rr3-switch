#!/usr/bin/env python3
"""Build a single flat BC1/DXT1 thumbnail pack (romfs/ui/mod_thumbs.bin) from all
installed AC car & track MOD preview.png files so the Switch Car & Track Visual
Browsers can load all 12 thumbnails per page in a single <2 ms frame with zero
libpng/zlib decoding and zero per-file DLC LZ4 seeks.

Binary layout (little-endian):
  Header (16 bytes):
    char     magic[4] = "RR3T"
    uint32_t version  = 1
    uint32_t count    = N
    uint16_t thumbW   = 256
    uint16_t thumbH   = 116
  Index table (N * 16 bytes, sorted ascending by hash64):
    uint64_t hash64     // FNV-1a 64-bit of lowercase("c:" + id) or lowercase("t:" + id)
    uint32_t crc32      // IEEE CRC32 of the same lowercased key (collision guard)
    uint32_t dataOffset // 64-byte aligned byte offset to 14,848-byte DXT1 payload
  Payload:
    N * 14,848 bytes of 256x116 opaque BC1/DXT1 blocks (64x29 = 1,856 blocks * 8 B).
"""
from __future__ import annotations

import argparse
from pathlib import Path
import struct
import time
import zlib
import numpy as np
from PIL import Image

THUMB_W = 256
THUMB_H = 116
BLOCKS_X = THUMB_W // 4  # 64
BLOCKS_Y = THUMB_H // 4  # 29
DXT1_BYTES_PER_THUMB = BLOCKS_X * BLOCKS_Y * 8  # 14,848 bytes

DEFAULT_MODS_DIR = Path(r"E:\Eden\user\sdmc\switch\rr3-native-rehost\mods")
DEFAULT_OUT_PATH = Path(r"E:\AI\RealRacing3-switch\native-switch\romfs\ui\mod_thumbs.bin")


def fnv1a_64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def rgb888_to_565(rgb: np.ndarray) -> np.ndarray:
    """rgb: (..., 3) float or uint8 in [0..255] -> uint16 RGB565."""
    c = np.clip(np.rint(rgb), 0, 255).astype(np.uint32)
    r5 = (c[..., 0] * 31 + 127) // 255
    g6 = (c[..., 1] * 63 + 127) // 255
    b5 = (c[..., 2] * 31 + 127) // 255
    return ((r5 << 11) | (g6 << 5) | b5).astype(np.uint16)


def rgb565_to_888_f32(c565: np.ndarray) -> np.ndarray:
    c = c565.astype(np.uint32)
    r5 = (c >> 11) & 31
    g6 = (c >> 5) & 63
    b5 = c & 31
    r = (r5 << 3) | (r5 >> 2)
    g = (g6 << 2) | (g6 >> 4)
    b = (b5 << 3) | (b5 >> 2)
    return np.stack([r, g, b], axis=-1).astype(np.float32)


def encode_dxt1_256x116(rgb_img: np.ndarray) -> bytes:
    """Fast high-quality vectorized BC1/DXT1 encoder for 256x116x3 uint8 RGB.
    Uses bounding-box inset + 1-pass covariance principal axis + least-squares refinement.
    """
    assert rgb_img.shape == (THUMB_H, THUMB_W, 3)
    # Reshape into (N_blocks, 16, 3)
    blocks = (
        rgb_img.reshape(BLOCKS_Y, 4, BLOCKS_X, 4, 3)
        .transpose(0, 2, 1, 3, 4)
        .reshape(-1, 16, 3)
        .astype(np.float32)
    )
    n = blocks.shape[0]

    # Perceptual weights for projection & error (BT.709-like)
    w = np.array([0.299, 0.587, 0.114], dtype=np.float32)

    # Initial endpoints via mean-centered covariance principal axis (power iteration)
    mean = blocks.mean(axis=1, keepdims=True)  # (n, 1, 3)
    centered = blocks - mean                   # (n, 16, 3)

    # Bounding box range vector as initial axis guess
    bmin = blocks.min(axis=1)
    bmax = blocks.max(axis=1)
    axis = bmax - bmin  # (n, 3)
    # 2 power-iteration steps on 3x3 covariance matrix C = centered^T @ centered
    cov = np.einsum("npi,npj->nij", centered, centered)  # (n, 3, 3)
    for _ in range(2):
        nxt = np.einsum("nij,nj->ni", cov, axis)
        norm = np.linalg.norm(nxt, axis=-1, keepdims=True)
        axis = np.where(norm > 1e-5, nxt / np.maximum(norm, 1e-5), axis)

    # Project pixels onto principal axis to pick extreme endpoints
    proj = np.einsum("npi,ni->np", centered, axis)  # (n, 16)
    idx_min = np.argmin(proj, axis=1)
    idx_max = np.argmax(proj, axis=1)
    ar = np.arange(n)
    ep0 = blocks[ar, idx_max].copy()  # (n, 3)
    ep1 = blocks[ar, idx_min].copy()  # (n, 3)

    # Inset slightly by 1/16 towards mean to reduce outlier stretch, then do 1 least-squares pass
    c0_u16 = rgb888_to_565(ep0)
    c1_u16 = rgb888_to_565(ep1)

    def assign_indices(c0_in: np.ndarray, c1_in: np.ndarray):
        # Ensure opaque 4-color mode (c0 > c1) whenever c0 != c1
        swap = c0_in < c1_in
        c0_s = np.where(swap, c1_in, c0_in)
        c1_s = np.where(swap, c0_in, c1_in)
        p0 = rgb565_to_888_f32(c0_s)
        p1 = rgb565_to_888_f32(c1_s)
        # 4-color palette matching exact DXT1 spec:
        # idx 0 -> p0, idx 1 -> p1, idx 2 -> (2*p0 + p1)/3, idx 3 -> (p0 + 2*p1)/3
        p2 = np.floor((2.0 * p0 + p1 + 1.0) / 3.0)
        p3 = np.floor((p0 + 2.0 * p1 + 1.0) / 3.0)
        pal = np.stack([p0, p1, p2, p3], axis=1)  # (n, 4, 3)
        diff = blocks[:, :, None, :] - pal[:, None, :, :]  # (n, 16, 4, 3)
        err = np.sum((diff * diff) * w[None, None, None, :], axis=-1)  # (n, 16, 4)
        best = np.argmin(err, axis=-1).astype(np.uint32)  # (n, 16)
        # For flat blocks (c0 == c1), force index 0 so 3-color mode never hits transparent index 3
        flat = (c0_s == c1_s)[:, None]
        best = np.where(flat, 0, best)
        return c0_s, c1_s, best, err

    c0_u16, c1_u16, best_idx, _ = assign_indices(c0_u16, c1_u16)

    # 1-pass least-squares endpoint refinement (standard Squish/stb_dxt trick)
    # Weights alpha for each DXT1 index: 0->1.0, 1->0.0, 2->2/3, 3->1/3
    alpha_lut = np.array([1.0, 0.0, 2.0 / 3.0, 1.0 / 3.0], dtype=np.float32)
    a = alpha_lut[best_idx]       # (n, 16)
    b = 1.0 - a
    aa = np.sum(a * a, axis=1)    # (n,)
    bb = np.sum(b * b, axis=1)    # (n,)
    ab = np.sum(a * b, axis=1)    # (n,)
    det = aa * bb - ab * ab       # (n,)
    valid = det > 1e-4
    inv_det = np.where(valid, 1.0 / np.maximum(det, 1e-4), 0.0)
    ax = np.sum(a[:, :, None] * blocks, axis=1)  # (n, 3)
    bx = np.sum(b[:, :, None] * blocks, axis=1)  # (n, 3)
    ref0 = (bb[:, None] * ax - ab[:, None] * bx) * inv_det[:, None]
    ref1 = (aa[:, None] * bx - ab[:, None] * ax) * inv_det[:, None]
    ref_c0 = np.where(valid, rgb888_to_565(ref0), c0_u16)
    ref_c1 = np.where(valid, rgb888_to_565(ref1), c1_u16)

    c0_r, c1_r, best_r, err_r = assign_indices(ref_c0, ref_c1)
    _, _, _, err_orig = assign_indices(c0_u16, c1_u16)
    tot_orig = np.sum(np.min(err_orig, axis=-1), axis=1)
    tot_ref = np.sum(np.min(err_r, axis=-1), axis=1)
    take_ref = tot_ref < tot_orig

    final_c0 = np.where(take_ref, c0_r, c0_u16).astype(np.uint16)
    final_c1 = np.where(take_ref, c1_r, c1_u16).astype(np.uint16)
    final_idx = np.where(take_ref[:, None], best_r, best_idx).astype(np.uint32)

    # Pack 16 2-bit indices per block into uint32 (LSB = pixel 0)
    shifts = (np.arange(16, dtype=np.uint32) * 2)[None, :]
    bits = np.bitwise_or.reduce(final_idx << shifts, axis=1).astype(np.uint32)

    out = np.empty((n, 8), dtype=np.uint8)
    out[:, 0] = final_c0 & 0xFF
    out[:, 1] = (final_c0 >> 8) & 0xFF
    out[:, 2] = final_c1 & 0xFF
    out[:, 3] = (final_c1 >> 8) & 0xFF
    out[:, 4] = bits & 0xFF
    out[:, 5] = (bits >> 8) & 0xFF
    out[:, 6] = (bits >> 16) & 0xFF
    out[:, 7] = (bits >> 24) & 0xFF
    return out.tobytes()


def decode_dxt1_256x116(blob: bytes) -> np.ndarray:
    """Reference decoder matching exact C++ runtime DXT1 decode, for PSNR verification."""
    arr = np.frombuffer(blob, dtype=np.uint8).reshape(-1, 8)
    c0 = arr[:, 0].astype(np.uint16) | (arr[:, 1].astype(np.uint16) << 8)
    c1 = arr[:, 2].astype(np.uint16) | (arr[:, 3].astype(np.uint16) << 8)
    bits = (
        arr[:, 4].astype(np.uint32)
        | (arr[:, 5].astype(np.uint32) << 8)
        | (arr[:, 6].astype(np.uint32) << 16)
        | (arr[:, 7].astype(np.uint32) << 24)
    )
    p0 = rgb565_to_888_f32(c0).astype(np.uint32)
    p1 = rgb565_to_888_f32(c1).astype(np.uint32)
    gt = (c0 > c1)[:, None]
    p2 = np.where(gt, (2 * p0 + p1 + 1) // 3, (p0 + p1) // 2)
    p3 = np.where(gt, (p0 + 2 * p1 + 1) // 3, np.zeros_like(p0))
    pal = np.stack([p0, p1, p2, p3], axis=1).astype(np.uint8)  # (n, 4, 3)
    n = arr.shape[0]
    shifts = (np.arange(16, dtype=np.uint32) * 2)[None, :]
    idx = (bits[:, None] >> shifts) & 3
    pix = pal[np.arange(n)[:, None], idx]  # (n, 16, 3)
    return (
        pix.reshape(BLOCKS_Y, BLOCKS_X, 4, 4, 3)
        .transpose(0, 2, 1, 3, 4)
        .reshape(THUMB_H, THUMB_W, 3)
    )


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mods-dir", type=Path, default=DEFAULT_MODS_DIR)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT_PATH)
    args = ap.parse_args()

    t0 = time.time()
    items: list[tuple[int, int, str, Path]] = []
    seen_hashes: dict[int, str] = {}

    for prefix, sub in (("c:", "cars"), ("t:", "tracks")):
        d = args.mods_dir / sub
        if not d.is_dir():
            continue
        for entry in sorted(d.iterdir()):
            if not entry.is_dir():
                continue
            prev = entry / "preview.png"
            if not prev.is_file():
                continue
            key_str = (prefix + entry.name).lower()
            key_bytes = key_str.encode("utf-8")
            h64 = fnv1a_64(key_bytes)
            c32 = zlib.crc32(key_bytes) & 0xFFFFFFFF
            if h64 in seen_hashes:
                raise RuntimeError(f"Hash collision: {key_str} vs {seen_hashes[h64]}")
            seen_hashes[h64] = key_str
            items.append((h64, c32, key_str, prev))

    items.sort(key=lambda x: (x[0], x[1]))
    count = len(items)
    assert count > 0, f"No preview.png found under {args.mods_dir}"

    header_sz = 16
    index_sz = count * 16
    payload_start = (header_sz + index_sz + 63) & ~63

    index_buf = bytearray()
    payload_buf = bytearray()
    psnr_samples: list[float] = []

    for i, (h64, c32, key_str, prev_path) in enumerate(items):
        with Image.open(prev_path) as im:
            im = im.convert("RGB")
            if im.size != (THUMB_W, THUMB_H):
                im = im.resize((THUMB_W, THUMB_H), Image.Resampling.LANCZOS)
            arr = np.asarray(im, dtype=np.uint8)
        dxt = encode_dxt1_256x116(arr)
        assert len(dxt) == DXT1_BYTES_PER_THUMB
        if i % 50 == 0:
            rec = decode_dxt1_256x116(dxt)
            mse = float(np.mean((arr.astype(np.float32) - rec.astype(np.float32)) ** 2))
            psnr = 99.0 if mse < 1e-6 else 10.0 * np.log10((255.0 * 255.0) / mse)
            psnr_samples.append(psnr)
        data_off = payload_start + len(payload_buf)
        index_buf += struct.pack("<QII", h64, c32, data_off)
        payload_buf += dxt

    args.out.parent.mkdir(parents=True, exist_ok=True)
    header = struct.pack("<4sIIHH", b"RR3T", 1, count, THUMB_W, THUMB_H)
    pad = b"\x00" * (payload_start - header_sz - index_sz)
    tmp_out = args.out.with_suffix(".bin.tmp")
    with tmp_out.open("wb") as f:
        f.write(header)
        f.write(index_buf)
        f.write(pad)
        f.write(payload_buf)
    tmp_out.replace(args.out)

    elapsed = time.time() - t0
    avg_psnr = sum(psnr_samples) / max(1, len(psnr_samples))
    min_psnr = min(psnr_samples) if psnr_samples else 0.0
    print(
        f"[OK] Wrote {args.out} | {count} thumbs ({THUMB_W}x{THUMB_H} BC1/DXT1) | "
        f"{args.out.stat().st_size / 1048576:.2f} MiB | "
        f"PSNR avg={avg_psnr:.2f} dB min={min_psnr:.2f} dB | {elapsed:.2f}s"
    )


if __name__ == "__main__":
    main()
