#!/usr/bin/env python3
"""Shared Real Racing 3 (Switch) binary & texture serialization library.

Produces byte-verified RR3 assets compatible with libRealRacing3.so (ARM64):
  - Scheme-0 uncompressed M3G v1.0 (2-section Vehicle & 3-section Track)
  - Automatic sub-mesh chunking (<= 28,000 verts, strictly below 32,768 VBO split)
  - Vehicle .points / _int.points v2 (exact 32x unit & axis swizzle)
  - Track collision .fmc v2 & v3 (exact CGroundCollision quantization + CCW + edge adjacency)
  - Track .spline v10 (centre_spline, start_spline, ai_spline, exact heading & Q4 widths)
  - Track .pvs v2 (spatial cell visibility grid)
  - Track gamemodes/*.evt (22 grid slots + intro camera)
  - Track minimap M3G ribbon
  - RR3 .dxt.dds.z texture encoder (DirectXTex texconv.exe + pure-NumPy DXT1/DXT5 fallback)
"""

from __future__ import annotations

import hashlib
import io
import math
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from dataclasses import dataclass
from typing import Iterable, Sequence

import numpy as np
from PIL import Image


M3G_MAGIC = b"\xabJSR184\xbb\r\n\x1a\n"
MAX_M3G_SUBMESH_VERTS = 28000

# Exact RR3 M3G Node tail (50 bytes) observed verbatim in vehicle & track M3G files.
MESH_NODE_TAIL_50B = bytes.fromhex(
    "010000000000000000000000800000803f0000803f0000803f"
    "00000000000000000000000000000000000101ffffffffff00"
)

# Exact Track CompositingMode & PolygonMode templates from Brands_Hatch/processed/high/hatch.m3g
TRACK_COMPOSITING_OPAQUE = bytes.fromhex(
    "00000000000000000000000001010101447f0000000000000000"
)
# Alpha-tested / alpha-blended variant (blending=ALPHA=64=0x40, alphaThreshold=0x60 = 0.38 crisp leaf/fence cutout)
TRACK_COMPOSITING_ALPHA = bytes.fromhex(
    "0000000000000000000000000101010140600000000000000000"
)
# Soft ground decal variant (M3G CompositingMode byte order: [12]=depthTest=1, [13]=depthWrite=0,
# [14]=colorWrite=1, [15]=alphaWrite=1, [16]=blending=ALPHA=0x40, [17]=alphaThreshold=0x00).
# Prevents road skidmarks, rubber grooves, and grass-blend decals from writing Z-buffer or punching sky holes!
TRACK_COMPOSITING_DECAL = bytes.fromhex(
    "0000000000000000000000000100010140000000000000000000"
)
# PolygonMode: CULL_BACK=0xa0 (160), CULL_NONE=0xa2 (162)
TRACK_POLYGON_CULL_BACK = bytes.fromhex("000000000000000000000000a0a5a8000001")
TRACK_POLYGON_CULL_NONE = bytes.fromhex("000000000000000000000000a2a5a8000001")

# Standard RR3 exterior material name table (indices match donor _a.m3g & _shared.m3g)
VEHICLE_EXT_MATERIALS = [
    "Vehicle Exterior_mm_ext",                # 0
    "Vehicle Exterior",                       # 1
    "driver",                                 # 2
    "Vehicle Exterior_mm_cab",                # 3
    "Vehicle Exterior_mm_rotor",              # 4
    "Vehicle Exterior_mm_tyre",               # 5
    "Vehicle Exterior_mm_misc",               # 6
    "Vehicle Exterior_mm_wheel",              # 7
    "Vehicle Exterior_mm_wheel_blur",         # 8
    "Vehicle Exterior_mm_headlight_glow",     # 9
    "Vehicle Exterior_mm_windows",            # 10
    "Vehicle Exterior_mm_lights",             # 11
    "Vehicle Exterior_mm_chassis",            # 12
    "Vehicle Exterior_mm_badges",             # 13
    "Vehicle Exterior_mm_windows_shattered",  # 14
    "Vehicle Exterior_mm_scratches",          # 15
]

VEHICLE_INT_MATERIALS = [
    "arms.psd",                               # 0
    "Vehicle Interior_mm_ext",                # 1
    "Vehicle Interior_mm_int",                # 2
    "Vehicle Interior_mm_sw",                 # 3
    "Vehicle Interior_mm_mat00",              # 4
    "Vehicle Interior_mm_mat01",              # 5
    "Vehicle Interior_mm_mat02",              # 6
    "Vehicle Interior_mm_mat03",              # 7
    "Vehicle Interior_mm_mat04",              # 8
    "Vehicle Interior_mm_mat05",              # 9
    "Vehicle Interior_mm_mat06",              # 10
    "Vehicle Interior_mm_windows",            # 11
    "Vehicle Interior_mm_windows_cracked",    # 12
]


_SUBPROCESS_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def find_texconv() -> pathlib.Path | None:
    """Locate DirectXTex texconv.exe (bundled PyInstaller exe, next to executable/script, repo .tools, or PATH)."""
    candidates: list[pathlib.Path] = []
    meipass = getattr(sys, "_MEIPASS", None)
    if meipass:
        candidates.append(pathlib.Path(meipass) / "texconv.exe")
    if getattr(sys, "frozen", False):
        candidates.append(pathlib.Path(sys.executable).resolve().parent / "texconv.exe")
    here = pathlib.Path(__file__).resolve().parent
    candidates.extend([
        here / "texconv.exe",
        here.parent / ".tools" / "hd-upscale" / "texconv.exe",
    ])
    for c in candidates:
        if c.is_file():
            return c
    which = shutil.which("texconv") or shutil.which("texconv.exe")
    return pathlib.Path(which) if which else None


# ---------------------------------------------------------------------------
# M3G Building Blocks
# ---------------------------------------------------------------------------

@dataclass
class M3gMeshSpec:
    name: str
    mat_index: int
    positions: np.ndarray          # (N, 3) float32 RR3 meters (Y-up, -Z front, +X right)
    normals: np.ndarray            # (N, 3) float32 unit normals
    uv0: np.ndarray                # (N, 2) float32 (u in [0..1] or tiling, v=0 top..1 bottom)
    indices: np.ndarray            # (3*T,) uint32/uint16 triangle indices
    colors: np.ndarray | None = None  # (N, 3) float32 [0..1] RGB (defaults to 1.0 white)
    uv1: np.ndarray | None = None     # (N, 2) float32 optional 2nd UV (lightmap)
    ext_ref_index: int = 0            # Track only: 0-based index into sec[1] ExternalReferences
    alpha_blend: bool = False         # Track only: alpha-tested/transparent CompositingMode
    double_sided: bool = False        # Track only: CULL_NONE PolygonMode
    depth_write: bool = True          # Track only: False -> TRACK_COMPOSITING_DECAL (depthWrite=0)


def wrap_mesh_uvs_for_m3g(spec: M3gMeshSpec) -> M3gMeshSpec:
    """Wrap large tiling UVs (>+-15) by integer offsets per UV-tile block so int16 UV*2048 NEVER clamps.

    On GL_REPEAT textures, shifting all 3 vertices of a triangle by the same integer (du, dv)
    is 100% bit-identical on the GPU while eliminating int16 saturation smearing on AC track roads/grass.
    """
    pos = np.asarray(spec.positions, dtype=np.float32).reshape(-1, 3)
    nrm = np.asarray(spec.normals, dtype=np.float32).reshape(-1, 3)
    uv0 = np.asarray(spec.uv0, dtype=np.float32).reshape(-1, 2)
    idx = np.asarray(spec.indices, dtype=np.uint32).reshape(-1)
    tri_cnt = len(idx) // 3
    if tri_cnt == 0 or len(pos) < 3:
        return spec
    if not np.all(np.isfinite(uv0)):
        uv0 = np.nan_to_num(uv0, nan=0.0, posinf=0.0, neginf=0.0)
    if float(np.max(np.abs(uv0))) <= 15.0:
        return spec

    tris = idx[: tri_cnt * 3].reshape(-1, 3)
    col = np.asarray(spec.colors, dtype=np.float32).reshape(-1, 3) if spec.colors is not None else None
    uv1 = np.asarray(spec.uv1, dtype=np.float32).reshape(-1, 2) if spec.uv1 is not None else None

    # Longest-UV-edge bisection: cleanly splits any triangle with UV span > 12.0 along its longest UV edge
    # (1 tri -> 2 tris with deduplicated shared midpoints) so long tiled roads, curbs, guardrails, and
    # repeating interior trim never suffer int16 UV clamping (|uv| >= 15.99 -> +/-32767) while avoiding
    # the 4x/pass vertex blowup of 1-to-4 splits and premature 400-tri / 2-pass aborts.
    max_uv_span = 12.0
    max_tris_cap = 200000
    for _ in range(12):
        ua = uv0[tris[:, 0], 0]; ub = uv0[tris[:, 1], 0]; uc = uv0[tris[:, 2], 0]
        va = uv0[tris[:, 0], 1]; vb = uv0[tris[:, 1], 1]; vc = uv0[tris[:, 2], 1]
        e0 = np.maximum(np.abs(ub - ua), np.abs(vb - va))  # edge (a, b)
        e1 = np.maximum(np.abs(uc - ub), np.abs(vc - vb))  # edge (b, c)
        e2 = np.maximum(np.abs(ua - uc), np.abs(va - vc))  # edge (c, a)
        tri_span = np.maximum(np.maximum(e0, e1), e2)
        big = tri_span > max_uv_span
        n_big = int(big.sum())
        if n_big == 0 or (len(tris) + n_big > max_tris_cap):
            break

        keep_t = tris[~big]
        sub_t = tris[big]
        a, b, c = sub_t[:, 0], sub_t[:, 1], sub_t[:, 2]
        # Pick longest UV edge per triangle: 0=(a,b), 1=(b,c), 2=(c,a)
        which = np.argmax(np.stack([e0[big], e1[big], e2[big]], axis=1), axis=1)
        ep0 = np.where(which == 0, a, np.where(which == 1, b, c))
        ep1 = np.where(which == 0, b, np.where(which == 1, c, a))

        # Deduplicate shared edge midpoints across adjacent big triangles
        lo = np.minimum(ep0, ep1).astype(np.uint64)
        hi = np.maximum(ep0, ep1).astype(np.uint64)
        ekeys = (lo << np.uint64(32)) | hi
        _, e_first, e_inv = np.unique(ekeys, return_index=True, return_inverse=True)
        u_p0 = ep0[e_first]
        u_p1 = ep1[e_first]

        base = len(pos)
        pos = np.vstack([pos, 0.5 * (pos[u_p0] + pos[u_p1])])
        new_n = nrm[u_p0] + nrm[u_p1]
        nl = np.linalg.norm(new_n, axis=1, keepdims=True)
        new_n = np.where(nl > 1e-6, new_n / np.maximum(nl, 1e-6), np.array([0.0, 1.0, 0.0], dtype=np.float32))
        nrm = np.vstack([nrm, new_n])
        uv0 = np.vstack([uv0, 0.5 * (uv0[u_p0] + uv0[u_p1])])
        if col is not None:
            col = np.vstack([col, 0.5 * (col[u_p0] + col[u_p1])])
        if uv1 is not None:
            uv1 = np.vstack([uv1, 0.5 * (uv1[u_p0] + uv1[u_p1])])

        mid = (base + e_inv).astype(np.uint32)
        # Preserve exact CCW winding for all 3 split orientations:
        #   which==0 (a,b): (a,m,c) & (m,b,c)
        #   which==1 (b,c): (a,b,m) & (a,m,c)
        #   which==2 (c,a): (a,b,m) & (m,b,c)
        t1_0 = a
        t1_1 = np.where(which == 0, mid, b)
        t1_2 = np.where(which == 0, c, mid)
        t2_0 = np.where(which == 1, a, mid)
        t2_1 = np.where(which == 1, mid, b)
        t2_2 = c
        t1 = np.stack([t1_0, t1_1, t1_2], axis=1)
        t2 = np.stack([t2_0, t2_1, t2_2], axis=1)
        tris = np.vstack([keep_t, t1, t2])

    # Quantize per-triangle integer UV origin in nearest 4-unit blocks:
    # |tri_mid - block| <= 2.0, so any triangle with span <= 12.0 stays strictly inside [-8.0, +8.0]
    # (|uv*2048| <= 16384, safely below int16 max 32767 and _pack_va_uv's median wrap threshold 12).
    tri_u_mid = 0.5 * (uv0[tris, 0].min(axis=1) + uv0[tris, 0].max(axis=1)).astype(np.float64)
    tri_v_mid = 0.5 * (uv0[tris, 1].min(axis=1) + uv0[tris, 1].max(axis=1)).astype(np.float64)
    bu = np.clip(np.rint(tri_u_mid / 4.0), -1e12, 1e12).astype(np.int64) * 4
    bv = np.clip(np.rint(tri_v_mid / 4.0), -1e12, 1e12).astype(np.int64) * 4

    # Deduplicate (orig_v, bu, bv) across triangle corners so shared vertices inside each block stay welded
    flat_v = tris.reshape(-1).astype(np.int64)
    flat_bu = np.repeat(bu, 3)
    flat_bv = np.repeat(bv, 3)
    keys = np.stack([flat_v, flat_bu, flat_bv], axis=1)
    dt = np.dtype((np.void, keys.dtype.itemsize * 3))
    kv = np.ascontiguousarray(keys).view(dt).ravel()
    _, first_i, inv = np.unique(kv, return_index=True, return_inverse=True)

    uv_orig = flat_v[first_i]
    bu_uniq = flat_bu[first_i].astype(np.float64)
    bv_uniq = flat_bv[first_i].astype(np.float64)

    new_uv0 = (uv0[uv_orig].astype(np.float64) - np.stack([bu_uniq, bv_uniq], axis=1)).astype(np.float32)

    return M3gMeshSpec(
        name=spec.name,
        mat_index=spec.mat_index,
        positions=pos[uv_orig],
        normals=nrm[uv_orig],
        uv0=new_uv0,
        indices=inv.astype(np.uint32),
        colors=col[uv_orig] if col is not None else None,
        uv1=uv1[uv_orig] if uv1 is not None else None,
        ext_ref_index=spec.ext_ref_index,
        alpha_blend=spec.alpha_blend,
        double_sided=spec.double_sided,
        depth_write=spec.depth_write,
    )


def split_mesh_spec(spec: M3gMeshSpec, max_verts: int = MAX_M3G_SUBMESH_VERTS) -> list[M3gMeshSpec]:
    """Ensure a mesh has <= max_verts unique vertices and valid triangle indices."""
    pos = np.asarray(spec.positions, dtype=np.float32).reshape(-1, 3)
    nrm = np.asarray(spec.normals, dtype=np.float32).reshape(-1, 3)
    uv0 = np.asarray(spec.uv0, dtype=np.float32).reshape(-1, 2)
    idx = np.asarray(spec.indices, dtype=np.uint32).reshape(-1)
    tri_cnt = len(idx) // 3
    if tri_cnt == 0 or len(pos) < 3:
        return []
    idx = idx[: tri_cnt * 3]
    col = (
        np.asarray(spec.colors, dtype=np.float32).reshape(-1, 3)
        if spec.colors is not None
        else None
    )
    uv1 = (
        np.asarray(spec.uv1, dtype=np.float32).reshape(-1, 2)
        if spec.uv1 is not None
        else None
    )

    if len(pos) <= max_verts and int(idx.max()) < len(pos):
        return [
            M3gMeshSpec(
                name=spec.name,
                mat_index=spec.mat_index,
                positions=pos,
                normals=nrm,
                uv0=uv0,
                indices=idx.astype(np.uint16),
                colors=col,
                uv1=uv1,
                ext_ref_index=spec.ext_ref_index,
                alpha_blend=spec.alpha_blend,
                double_sided=spec.double_sided,
                depth_write=spec.depth_write,
            )
        ]

    # Split triangles into chunks whose unique vertex count packs greedily up to max_verts
    # (critical for RR3 car interiors which have only 4 recognized mesh slots, and reduces draw calls on tracks).
    tris = idx.reshape(-1, 3)
    chunks: list[M3gMeshSpec] = []
    start = 0
    part_idx = 0
    n_tris = len(tris)
    while start < n_tris:
        # Exponentially probe upper bound, then binary-search exact largest slice with <= max_verts unique verts
        lo = start + 1
        hi = min(n_tris, start + max(500, max_verts // 2))
        while hi < n_tris:
            if len(np.unique(tris[start:hi])) <= max_verts:
                lo = hi
                hi = min(n_tris, start + (hi - start) * 2)
            else:
                break
        if len(np.unique(tris[start:hi])) <= max_verts:
            end = hi
        else:
            # Binary search in [lo, hi) for largest end with <= max_verts unique vertices
            l_b, r_b = lo, hi
            while r_b - l_b > 256:
                mid = (l_b + r_b) // 2
                if len(np.unique(tris[start:mid])) <= max_verts:
                    l_b = mid
                else:
                    r_b = mid
            end = l_b
            # Safety shrink if initial lo exceeded max_verts (very dense triangle soup)
            while end > start + 1 and len(np.unique(tris[start:end])) > max_verts:
                end = start + max(1, (end - start) // 2)
        sub_tris = tris[start:end]
        uniq, inv = np.unique(sub_tris, return_inverse=True)
        part_name = spec.name if (start == 0 and end == n_tris) else f"{spec.name}_p{part_idx}"
        chunks.append(
            M3gMeshSpec(
                name=part_name,
                mat_index=spec.mat_index,
                positions=pos[uniq],
                normals=nrm[uniq],
                uv0=uv0[uniq],
                indices=inv.astype(np.uint16),
                colors=col[uniq] if col is not None else None,
                uv1=uv1[uniq] if uv1 is not None else None,
                ext_ref_index=spec.ext_ref_index,
                alpha_blend=spec.alpha_blend,
                double_sided=spec.double_sided,
                depth_write=spec.depth_write,
            )
        )
        start = end
        part_idx += 1
    return chunks


def _pack_obj(otype: int, payload: bytes) -> bytes:
    return struct.pack("<BI", otype, len(payload)) + payload


def _pack_section(objs: list[tuple[int, bytes]]) -> bytes:
    body = b"".join(_pack_obj(ot, od) for ot, od in objs)
    total_len = 9 + len(body) + 4
    header = struct.pack("<BII", 0, total_len, len(body))  # Scheme 0 UNCOMPRESSED
    csum = zlib.adler32(header + body) & 0xFFFFFFFF
    return header + body + struct.pack("<I", csum)


def _pack_header_section(has_ext_refs: bool, total_file_size: int) -> bytes:
    author = b"Firemint Game Development 2005\x00"
    payload = struct.pack("<BBBII", 1, 0, 1 if has_ext_refs else 0, total_file_size, total_file_size) + author
    return _pack_section([(0, payload)])


def _pack_va_pos(positions: np.ndarray) -> bytes:
    pos = np.asarray(positions, dtype="<f4").reshape(-1, 3)
    vc = len(pos)
    return b"\x00" * 12 + struct.pack("<BBBH", 4, 3, 0, vc) + pos.tobytes()


def _pack_va_uv(uv: np.ndarray, allow_median_wrap: bool = True) -> bytes:
    uv_f = np.asarray(uv, dtype=np.float64).reshape(-1, 2)
    if not np.all(np.isfinite(uv_f)):
        uv_f = np.nan_to_num(uv_f, nan=0.0, posinf=0.0, neginf=0.0)
    vc = len(uv_f)
    # Keep tiling UVs inside int16 range [-32000..32000] by wrapping per-mesh average integer offset
    # if needed, while preserving fractional continuity.
    u_vals = uv_f[:, 0].copy()
    v_vals = uv_f[:, 1].copy()
    if vc > 0 and allow_median_wrap:
        u_mean = math.floor(float(np.median(u_vals)))
        v_mean = math.floor(float(np.median(v_vals)))
        if abs(u_mean) >= 12:
            u_vals -= u_mean
        if abs(v_mean) >= 12:
            v_vals -= v_mean
    u_i16 = np.clip(np.rint(u_vals * 2048.0), -32767, 32767).astype("<i2")
    v_i16 = np.clip(np.rint(-v_vals * 2048.0), -32767, 32767).astype("<i2")
    packed = np.empty((vc, 2), dtype="<i2")
    packed[:, 0] = u_i16
    packed[:, 1] = v_i16
    return b"\x00" * 12 + struct.pack("<BBBH", 2, 2, 0, vc) + packed.tobytes()


def _pack_va_norm(normals: np.ndarray) -> bytes:
    n = np.asarray(normals, dtype=np.float64).reshape(-1, 3)
    lens = np.linalg.norm(n, axis=1, keepdims=True)
    n = np.where(lens > 1e-8, n / np.maximum(lens, 1e-8), np.array([0.0, 1.0, 0.0]))
    ni = np.clip(np.rint(n * 4096.0), -4096, 4096).astype("<i2")
    return b"\x00" * 12 + struct.pack("<BBBH", 2, 3, 0, len(ni)) + ni.tobytes()


def _pack_va_color(colors: np.ndarray | None, vc: int) -> bytes:
    if colors is None:
        ci = np.full((vc, 3), 4096, dtype="<i2")
    else:
        c = np.clip(np.asarray(colors, dtype=np.float64).reshape(-1, 3), 0.0, 1.0)
        ci = np.clip(np.rint(c * 4096.0), 0, 4096).astype("<i2")
    return b"\x00" * 12 + struct.pack("<BBBH", 2, 3, 0, vc) + ci.tobytes()


def _pack_vb(
    pos_oid: int,
    norm_oid: int,
    col_oid: int,
    tc_oids: list[int],
    pos_scale: float = 1.0,
) -> bytes:
    tc_scale = 1.0 / 512.0  # 0x3b000000 verbatim from RR3 depot
    out = bytearray(b"\x00" * 12)
    out += b"\xff\xff\xff\xff"  # defaultColor
    out += struct.pack("<I4f", pos_oid, 0.0, 0.0, 0.0, pos_scale)
    out += struct.pack("<III", norm_oid, col_oid, len(tc_oids))
    for toid in tc_oids:
        out += struct.pack("<I4f", toid, 0.0, 0.0, 0.0, tc_scale)
    return bytes(out)


def _pack_tsa(indices: np.ndarray) -> bytes:
    idx = np.asarray(indices, dtype=np.uint32).reshape(-1)
    icnt = len(idx)
    max_i = int(idx.max()) if icnt else 0
    # Object3D(uid=0, acnt=0, upcnt=1) + userParam(pid=0, len=1, val=0)
    hdr = struct.pack("<IIIII", 0, 0, 1, 0, 1) + b"\x00"
    if max_i < 256:
        enc = 0x81
        ibytes = idx.astype("<u1").tobytes()
    else:
        enc = 0x82
        ibytes = idx.astype("<u2").tobytes()
    return hdr + struct.pack("<BI", enc, icnt) + ibytes + struct.pack("<II", 1, icnt)


def _pack_mesh(name: str, mat_index: int, vb_oid: int, tsa_oid: int, app_oid: int) -> bytes:
    name_b = name.encode("ascii", errors="replace")
    # Object3D(uid=0, acnt=0, upcnt=6) — exact match to 100% of stock RR3 vehicle & track M3Gs
    ups = [
        (0, b"\x00"),
        (1, b"\x00"),
        (2, struct.pack("<I", len(name_b))),
        (3, b"\x00"),
        (4, b"\x01"),
        (5, struct.pack("<I", int(mat_index))),
    ]
    out = bytearray(struct.pack("<III", 0, 0, len(ups)))
    for pid, val in ups:
        out += struct.pack("<II", pid, len(val)) + val
    out += name_b + b"\x00"
    out += MESH_NODE_TAIL_50B
    out += struct.pack("<IIII", vb_oid, 1, tsa_oid, app_oid)
    return bytes(out)


def _pack_material_table(material_names: Sequence[str]) -> bytes:
    out = bytearray(struct.pack("<I", len(material_names)))
    for m in material_names:
        out += m.encode("ascii", errors="replace") + b"\x00"
    return bytes(out)


def build_vehicle_m3g(
    meshes: Sequence[M3gMeshSpec],
    material_names: Sequence[str] = VEHICLE_EXT_MATERIALS,
    num_uv_sets: int = 1,
    max_submesh_verts: int = MAX_M3G_SUBMESH_VERTS,
) -> bytes:
    """Serialize a 2-section Scheme-0 RR3 Vehicle .m3g file."""
    expanded: list[M3gMeshSpec] = []
    for m in meshes:
        expanded.extend(split_mesh_spec(wrap_mesh_uvs_for_m3g(m), max_submesh_verts))

    objs: list[tuple[int, bytes]] = []
    oid = 2  # OID 1 is Header in sec[0]

    for m in expanded:
        vc = len(m.positions)
        pos_oid = oid; objs.append((20, _pack_va_pos(m.positions))); oid += 1
        uv0_oid = oid; objs.append((20, _pack_va_uv(m.uv0))); oid += 1
        uv1_oid = 0
        if num_uv_sets >= 2:
            uv1_arr = m.uv1 if m.uv1 is not None else np.full((vc, 2), 0.5, dtype=np.float32)
            uv1_oid = oid; objs.append((20, _pack_va_uv(uv1_arr, allow_median_wrap=False))); oid += 1
        nrm_oid = oid; objs.append((20, _pack_va_norm(m.normals))); oid += 1
        if m.colors is not None:
            col_oid = oid; objs.append((20, _pack_va_color(m.colors, vc))); oid += 1
        else:
            col_oid = 0

        tc_oids = [uv0_oid] if num_uv_sets == 1 else [uv0_oid, uv1_oid]
        vb_oid = oid; objs.append((21, _pack_vb(pos_oid, nrm_oid, col_oid, tc_oids))); oid += 1
        tsa_oid = oid; objs.append((11, _pack_tsa(m.indices))); oid += 1
        objs.append((14, _pack_mesh(m.name, m.mat_index, vb_oid, tsa_oid, 0))); oid += 1

    objs.append((24, _pack_material_table(material_names)))
    sec1 = _pack_section(objs)

    # Header section is always 60 bytes; total = 12 + 60 + len(sec1)
    total_size = len(M3G_MAGIC) + 60 + len(sec1)
    sec0 = _pack_header_section(has_ext_refs=False, total_file_size=total_size)
    assert len(sec0) == 60
    return M3G_MAGIC + sec0 + sec1


def build_track_m3g(
    meshes: Sequence[M3gMeshSpec],
    ext_ref_paths: Sequence[str],
    material_names: Sequence[str],
    already_expanded: bool = False,
) -> bytes:
    """Serialize a 3-section Scheme-0 RR3 Track .m3g file with ExternalReferences."""
    if already_expanded:
        expanded = list(meshes)
    else:
        expanded = []
        for m in meshes:
            expanded.extend(split_mesh_spec(wrap_mesh_uvs_for_m3g(m), MAX_M3G_SUBMESH_VERTS))

    ext_objs: list[tuple[int, bytes]] = []
    for p in ext_ref_paths:
        ext_objs.append((255, p.encode("ascii", errors="replace") + b"\x00"))
    if not ext_objs:
        ext_objs.append((255, b"C:\\MobileDevelopment\\project_monet_artdev\\Tracks\\Brands_Hatch\\resources\\acmod\\default.psd\x00"))

    sec1 = _pack_section(ext_objs)

    objs: list[tuple[int, bytes]] = []
    oid = 2 + len(ext_objs)

    for m in expanded:
        vc = len(m.positions)
        cm_oid = oid
        if m.alpha_blend:
            cm_bytes = TRACK_COMPOSITING_ALPHA if m.depth_write else TRACK_COMPOSITING_DECAL
        else:
            cm_bytes = TRACK_COMPOSITING_OPAQUE
        objs.append((6, cm_bytes)); oid += 1

        pm_oid = oid
        pm_bytes = TRACK_POLYGON_CULL_NONE if m.double_sided else TRACK_POLYGON_CULL_BACK
        objs.append((8, pm_bytes)); oid += 1

        ext_oid = 2 + max(0, min(m.ext_ref_index, len(ext_objs) - 1))
        t2d_oid = oid
        t2d_payload = (
            b"\x00" * 14
            + struct.pack("<I", ext_oid)
            + b"\x00\x00\x00\xe4\xf1\xf1\xd0\xd2"
        )
        objs.append((17, t2d_payload)); oid += 1

        app_oid = oid
        app_cm = cm_oid if m.alpha_blend else 0
        app_payload = (
            b"\x00" * 12
            + b"\x00"  # layer 0
            + struct.pack("<IIIIII", app_cm, 0, pm_oid, 0, 1, t2d_oid)
        )
        objs.append((3, app_payload)); oid += 1

        pos_oid = oid; objs.append((20, _pack_va_pos(m.positions))); oid += 1
        uv0_oid = oid; objs.append((20, _pack_va_uv(m.uv0))); oid += 1
        # uv1 lightmap centered at (0.5, 0.5) so uniform white lightmap samples cleanly
        uv1_arr = (
            m.uv1
            if m.uv1 is not None
            else np.full((vc, 2), 0.5, dtype=np.float32)
        )
        uv1_oid = oid; objs.append((20, _pack_va_uv(uv1_arr))); oid += 1
        nrm_oid = oid; objs.append((20, _pack_va_norm(m.normals))); oid += 1
        if m.colors is not None:
            col_oid = oid; objs.append((20, _pack_va_color(m.colors, vc))); oid += 1
        else:
            col_oid = 0

        vb_oid = oid; objs.append((21, _pack_vb(pos_oid, nrm_oid, col_oid, [uv0_oid, uv1_oid]))); oid += 1
        tsa_oid = oid; objs.append((11, _pack_tsa(m.indices))); oid += 1
        objs.append((14, _pack_mesh(m.name, m.mat_index, vb_oid, tsa_oid, app_oid))); oid += 1

    objs.append((24, _pack_material_table(material_names)))
    sec2 = _pack_section(objs)

    total_size = len(M3G_MAGIC) + 60 + len(sec1) + len(sec2)
    sec0 = _pack_header_section(has_ext_refs=True, total_file_size=total_size)
    assert len(sec0) == 60
    return M3G_MAGIC + sec0 + sec1 + sec2


def build_minimap_m3g(center_pts_m3g: np.ndarray, half_width: float = 12.0) -> bytes:
    """Build a clean 2-section flat ribbon minimap .m3g (matching indy/hatch_minimap.m3g)."""
    pts = np.asarray(center_pts_m3g, dtype=np.float64).reshape(-1, 3)
    n = len(pts)
    if n < 3:
        pts = np.array([[0.0, 0.0, 0.0], [50.0, 0.0, 0.0], [50.0, 0.0, 50.0], [0.0, 0.0, 50.0]])
        n = len(pts)
    # Resample to ~200 points for crisp smooth minimap
    target_n = min(max(n, 48), 240)
    if n > target_n:
        idxs = np.linspace(0, n - 1, target_n, endpoint=False).astype(int)
        pts = pts[idxs]
        n = len(pts)

    verts = np.zeros((n * 2, 3), dtype=np.float32)
    uvs = np.zeros((n * 2, 2), dtype=np.float32)
    for i in range(n):
        p_prev = pts[(i - 1) % n]
        p_next = pts[(i + 1) % n]
        tx = p_next[0] - p_prev[0]
        tz = p_next[2] - p_prev[2]
        tlen = math.hypot(tx, tz) or 1.0
        nx, nz = -tz / tlen, tx / tlen
        verts[i * 2] = [pts[i, 0] + nx * half_width, 0.0, pts[i, 2] + nz * half_width]
        verts[i * 2 + 1] = [pts[i, 0] - nx * half_width, 0.0, pts[i, 2] - nz * half_width]
        u = float(i) / float(n)
        uvs[i * 2] = [u, 0.0]
        uvs[i * 2 + 1] = [u, 1.0]

    tris = []
    for i in range(n):
        j = (i + 1) % n
        a, b = i * 2, i * 2 + 1
        c, d = j * 2, j * 2 + 1
        tris.extend([a, b, c, b, d, c])
    normals = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (n * 2, 1))
    spec = M3gMeshSpec(
        name="minimap_track_ribbon",
        mat_index=0,
        positions=verts,
        normals=normals,
        uv0=uvs,
        indices=np.array(tris, dtype=np.uint16),
    )
    return build_vehicle_m3g([spec], material_names=["Standard_7"], num_uv_sets=1)


# ---------------------------------------------------------------------------
# Vehicle .points v2 Writer
# ---------------------------------------------------------------------------

def write_points_v2(entries: Sequence[tuple[int, str, Sequence[float], bytes | None]]) -> bytes:
    """Serialize RR3 .points / _int.points v2 file.

    Each entry is (entry_type, name, m3g_xyz_meters, extra_bytes_or_None):
      - entry_type 0 = POINT (name\\0 + 3 floats)
      - entry_type 1 = SPLINE (name\\0 + extra raw spline payload, or 3 floats + default)
      - entry_type 2 = HINGE (name\\0 + 3 floats + 3x3 identity matrix 36 bytes)
    Automatically applies exact RR3 transform:
      raw_x = +32 * m3g_x, raw_y = -32 * m3g_z, raw_z = +32 * m3g_y
    """
    out = bytearray(struct.pack("<HH", 2, len(entries)))
    ident_3x3 = struct.pack("<9f", 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0)
    for etype, name, m3g_xyz, extra in entries:
        mx, my, mz = float(m3g_xyz[0]), float(m3g_xyz[1]), float(m3g_xyz[2])
        rx, ry, rz = mx * 32.0, -mz * 32.0, my * 32.0
        rec = bytearray(name.encode("ascii") + b"\x00")
        rec += struct.pack("<3f", rx, ry, rz)
        if extra is not None:
            rec += extra
        elif etype == 2:
            rec += ident_3x3
        out += struct.pack("<HH", int(etype), len(rec))
        out += rec
    return bytes(out)


# ---------------------------------------------------------------------------
# Track Collision .fmc (v2 & v3) Writer
# ---------------------------------------------------------------------------

FMC_FLAG_ROAD = 0x4001
FMC_FLAG_RUNOFF = 0x0001
FMC_FLAG_KERB = 0x0802
FMC_FLAG_GRAVEL = 0x1002
FMC_FLAG_GRASS = 0x8002


def build_fmc(
    positions_m3g: np.ndarray,
    triangles: np.ndarray,
    surface_flags: np.ndarray,
    version: int = 3,
) -> bytes:
    """Serialize RR3 CGroundCollision .fmc (v3 for indy/, v2 for processed/).

    Coordinates:
      fmc_x = +m3g_x, fmc_y = -m3g_z, fmc_z = +m3g_y (UP)
    Enforces:
      - Signed int16 vertex quantization with exact CGroundCollision bit shifts
      - Vertex welding of identical quantized grid vertices
      - Strict removal of zero-area 2D-XY triangles
      - 100% CCW winding in 2D XY ((v1-v0) x (v2-v0) > 0)
      - Exact undirected triangle edge adjacency (adj0, adj1, adj2; -1 = boundary)
    """
    pos = np.asarray(positions_m3g, dtype=np.float64).reshape(-1, 3)
    tris = np.asarray(triangles, dtype=np.int64).reshape(-1, 3)
    flags = np.asarray(surface_flags, dtype=np.uint16).reshape(-1)
    if len(pos) < 3 or len(tris) == 0:
        raise ValueError("Cannot build .fmc from empty collision mesh")

    # Convert RR3 M3G (x, y_up, z) -> FMC (x, -z, y_up)
    fx = pos[:, 0]
    fy = -pos[:, 2]
    fz = pos[:, 1]

    cx = 0.5 * (float(fx.min()) + float(fx.max()))
    cy = 0.5 * (float(fy.min()) + float(fy.max()))
    cz = 0.5 * (float(fz.min()) + float(fz.max()))

    span_xy = max(float(fx.max() - fx.min()), float(fy.max() - fy.min()), 1.0)
    span_z = max(float(fz.max() - fz.min()), 1.0)

    # CGroundCollision dequantization: step_m = 2^(shift_raw - 16)
    # int16 range is +-32767 -> half-span covered = 32000 * 2^(shift_raw - 16)
    def pick_shift(span: float, min_shift: int) -> int:
        s = min_shift
        while s < 16 and (31000.0 * (2.0 ** (s - 16))) < (span * 0.55):
            s += 1
        return s

    shift_xy = pick_shift(span_xy, 10)  # default 10 -> 1/64m step, +-512m
    shift_z = pick_shift(span_z, 6)     # default 6 -> 1/1024m step, +-32m
    if version == 2:
        shift_xy = max(shift_xy, shift_z)
        shift_z = shift_xy

    # Align origin to shift grid so CGroundCollision's bit-masking is exact!
    def align_origin_q16(val_m: float, shift_raw: int) -> int:
        q16 = int(round(val_m * 65536.0))
        s = shift_raw - 8
        if s > 0:
            mask = ~((1 << s) - 1)
            q16 &= mask
        return q16

    ox = align_origin_q16(cx, shift_xy)
    oy = align_origin_q16(cy, shift_xy)
    oz = align_origin_q16(cz, shift_z)

    step_xy_m = 2.0 ** (shift_xy - 16)
    step_z_m = 2.0 ** (shift_z - 16)
    ox_m = ox / 65536.0
    oy_m = oy / 65536.0
    oz_m = oz / 65536.0

    qx = np.clip(np.rint((fx - ox_m) / step_xy_m), -32767, 32767).astype(np.int16)
    qy = np.clip(np.rint((fy - oy_m) / step_xy_m), -32767, 32767).astype(np.int16)
    qz = np.clip(np.rint((fz - oz_m) / step_z_m), -32767, 32767).astype(np.int16)

    qverts = np.stack([qx, qy, qz], axis=1)

    # Weld identical quantized vertices (critical for accurate edge adjacency!)
    # Pack (qx, qy, qz) into uint64 key for O(N log N) numpy unique
    keys = (
        (qverts[:, 0].astype(np.int64) + 32768)
        | ((qverts[:, 1].astype(np.int64) + 32768) << 16)
        | ((qverts[:, 2].astype(np.int64) + 32768) << 32)
    )
    _, first_idx, inv_map = np.unique(keys, return_index=True, return_inverse=True)
    wverts = qverts[first_idx]  # (Nv, 3) int16
    wtris = inv_map[tris]       # (Nt, 3) int64

    # Remove degenerate / zero-area 2D-XY triangles and enforce CCW in 2D XY
    v0 = wverts[wtris[:, 0]].astype(np.int64)
    v1 = wverts[wtris[:, 1]].astype(np.int64)
    v2 = wverts[wtris[:, 2]].astype(np.int64)
    cross2d = (v1[:, 0] - v0[:, 0]) * (v2[:, 1] - v0[:, 1]) - (v1[:, 1] - v0[:, 1]) * (v2[:, 0] - v0[:, 0])
    valid_mask = (cross2d != 0) & (wtris[:, 0] != wtris[:, 1]) & (wtris[:, 1] != wtris[:, 2]) & (wtris[:, 2] != wtris[:, 0])

    wtris = wtris[valid_mask].copy()
    wflags = flags[valid_mask].copy()
    cross2d = cross2d[valid_mask]

    # Flip CW triangles (cross2d < 0) to CCW
    cw = cross2d < 0
    if np.any(cw):
        tmp = wtris[cw, 1].copy()
        wtris[cw, 1] = wtris[cw, 2]
        wtris[cw, 2] = tmp

    # Deduplicate triangles sharing identical vertex sets (keep highest-priority surface: road > kerb > runoff > grass)
    # Build edge adjacency map: edge (min(a,b), max(a,b)) -> list of (tri_idx, edge_slot)
    nt = len(wtris)
    if nt == 0:
        raise ValueError("All collision triangles were degenerate in 2D XY")

    adj = np.full((nt, 3), -1, dtype=np.int32)
    edge_map: dict[tuple[int, int], tuple[int, int]] = {}
    t_list = wtris.tolist()
    for ti, (a, b, c) in enumerate(t_list):
        for slot, (u, v) in enumerate(((a, b), (b, c), (c, a))):
            ek = (u, v) if u < v else (v, u)
            prev = edge_map.get(ek)
            if prev is None:
                edge_map[ek] = (ti, slot)
            else:
                pti, pslot = prev
                if adj[pti, pslot] == -1 and adj[ti, slot] == -1:
                    adj[pti, pslot] = ti
                    adj[ti, slot] = pti

    # Serialize binary
    out = bytearray()
    nv = len(wverts)
    if version == 3:
        out += struct.pack("<IiiiHHI", 3, ox, oy, oz, shift_xy, shift_z, nv)
    else:
        out += struct.pack("<HiiiHI", 2, ox, oy, oz, shift_xy, nv)

    out += wverts.astype("<i2").tobytes()
    if len(out) % 4 != 0:
        out += b"\x00" * (4 - (len(out) % 4))

    out += struct.pack("<I", nt)
    # Vectorized 36-byte triangle struct: <HHI3I3iI
    tri_dtype = np.dtype(
        [
            ("flags", "<u2"),
            ("sub", "<u2"),
            ("meta4", "<u4"),
            ("v0", "<u4"),
            ("v1", "<u4"),
            ("v2", "<u4"),
            ("a0", "<i4"),
            ("a1", "<i4"),
            ("a2", "<i4"),
            ("meta32", "<u4"),
        ]
    )
    trec = np.zeros(nt, dtype=tri_dtype)
    trec["flags"] = wflags
    trec["v0"] = wtris[:, 0].astype(np.uint32)
    trec["v1"] = wtris[:, 1].astype(np.uint32)
    trec["v2"] = wtris[:, 2].astype(np.uint32)
    trec["a0"] = adj[:, 0]
    trec["a1"] = adj[:, 1]
    trec["a2"] = adj[:, 2]
    trec["meta32"] = 0xFFFFFFFF
    out += trec.tobytes()
    return bytes(out)


# ---------------------------------------------------------------------------
# Track .spline v10 Writer
# ---------------------------------------------------------------------------

def _resample_closed_loop(
    pts_m3g: np.ndarray,
    left_w: np.ndarray,
    right_w: np.ndarray,
    spacing_m: float,
    target_count: int | None = None,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Uniformly resample a closed 3D loop (m3g coords) and widths."""
    pts = np.asarray(pts_m3g, dtype=np.float64).reshape(-1, 3)
    lw = np.asarray(left_w, dtype=np.float64).reshape(-1)
    rw = np.asarray(right_w, dtype=np.float64).reshape(-1)
    n = len(pts)
    # Close loop explicitly for cumulative arc length
    pts_c = np.vstack([pts, pts[0:1]])
    lw_c = np.append(lw, lw[0])
    rw_c = np.append(rw, rw[0])
    seg = np.linalg.norm(np.diff(pts_c[:, [0, 2]], axis=0), axis=1)
    cum = np.concatenate([[0.0], np.cumsum(seg)])
    total_len = float(cum[-1])
    if total_len < 10.0:
        raise ValueError("Track spline length is too short (<10m)")

    if target_count is None:
        target_count = max(32, min(1024, int(round(total_len / spacing_m))))
    sample_s = np.linspace(0.0, total_len, target_count, endpoint=False)

    out_pts = np.empty((target_count, 3), dtype=np.float64)
    for k in range(3):
        out_pts[:, k] = np.interp(sample_s, cum, pts_c[:, k])
    out_lw = np.interp(sample_s, cum, lw_c)
    out_rw = np.interp(sample_s, cum, rw_c)
    return out_pts, out_lw, out_rw, sample_s


def build_spline_v10(
    center_pts_m3g: np.ndarray,
    left_widths: np.ndarray,
    right_widths: np.ndarray,
    guid_hex: str | None = None,
    outer_left: np.ndarray | None = None,
    outer_right: np.ndarray | None = None,
) -> bytes:
    """Serialize RR3 .spline v10 (centre_spline, start_spline, ai_spline).

    When outer_left / outer_right (real measured wall/barrier distances in meters) are provided,
    they are resampled cleanly onto start_spline & ai_spline (ol/orr) instead of hardcoded +5m.
    """
    c_pts, c_lw, c_rw, _ = _resample_closed_loop(center_pts_m3g, left_widths, right_widths, spacing_m=16.0)
    n_center = len(c_pts)
    s_pts, s_lw, s_rw, s_arc = _resample_closed_loop(
        center_pts_m3g, left_widths, right_widths, spacing_m=8.0, target_count=n_center * 2
    )
    if outer_left is not None and outer_right is not None and len(outer_left) == len(center_pts_m3g):
        _, s_ol, s_orr, _ = _resample_closed_loop(
            center_pts_m3g, outer_left, outer_right, spacing_m=8.0, target_count=n_center * 2
        )
    else:
        s_ol = s_lw + 5.0
        s_orr = s_rw + 5.0

    if guid_hex is None:
        guid_hex = hashlib.md5(c_pts.tobytes()).hexdigest()
    guid_b = guid_hex[:32].ljust(32, "0").encode("ascii")

    def pack_chunk(
        name: str,
        pts: np.ndarray,
        lw: np.ndarray,
        rw: np.ndarray,
        ol_arr: np.ndarray | None,
        orr_arr: np.ndarray | None,
        arc: np.ndarray | None,
        is_center: bool,
    ) -> bytes:
        n = len(pts)
        nb = name.encode("ascii")
        buf = bytearray(struct.pack("<I", len(nb)) + nb + struct.pack("<H", n))
        for i in range(n):
            x0, y0, z0 = pts[i]
            x1, _, z1 = pts[(i + 1) % n]
            dx = x1 - x0
            dy = z1 - z0  # spline y == m3g z
            h_deg = (180.0 - math.degrees(math.atan2(dy, dx))) % 360.0
            h_u16 = int(round(h_deg * 65536.0 / 360.0)) & 0xFFFF
            h_i16 = h_u16 - 65536 if h_u16 >= 32768 else h_u16

            ix = int(round(x0 * 16.0))
            iy = int(round(z0 * 16.0))
            if is_center:
                iz = 0
                buf += struct.pack("<3i5hI", ix, iy, iz, h_i16, 0, 0, 0, 0, 0)
            else:
                iz = int(round(-y0 * 16.0))
                l_w = max(2.0, float(lw[i]))
                r_w = max(2.0, float(rw[i]))
                o_l = max(l_w + 0.4, min(50.0, float(ol_arr[i]))) if ol_arr is not None else (l_w + 5.0)
                o_r = max(r_w + 0.4, min(50.0, float(orr_arr[i]))) if orr_arr is not None else (r_w + 5.0)
                rl = max(-30000, min(30000, int(round(-l_w * 16.0))))
                rr = max(-30000, min(30000, int(round(r_w * 16.0))))
                ol = max(-30000, min(30000, int(round(-o_l * 16.0))))
                orr = max(-30000, min(30000, int(round(o_r * 16.0))))
                arc_q8 = int(round(float(arc[i]) * 256.0)) if arc is not None else 0
                buf += struct.pack("<3i5hI", ix, iy, iz, h_i16, rl, rr, ol, orr, arc_q8)
        return bytes(buf)

    out = bytearray(struct.pack("<HHI", 0xFFFF, 10, len(guid_b)) + guid_b + struct.pack("<H", 3))
    out += pack_chunk("centre_spline", c_pts, c_lw, c_rw, None, None, None, is_center=True)
    out += pack_chunk("start_spline", s_pts, s_lw, s_rw, s_ol, s_orr, s_arc, is_center=False)
    out += pack_chunk("ai_spline", s_pts, s_lw, s_rw, s_ol, s_orr, s_arc, is_center=False)

    # Pad to 4096B boundary like depot .spline files
    rem = len(out) % 4096
    if rem:
        out += b"\x00" * (4096 - rem)
    return bytes(out)


# ---------------------------------------------------------------------------
# Track .pvs v2 Writer
# ---------------------------------------------------------------------------

def build_pvs_v2(
    mesh_aabbs_m3g: Sequence[tuple[np.ndarray, np.ndarray]],
    cell_size: float = 32.0,
    view_radius: float = 900.0,
    max_bytes: int = 2_200_000,
) -> bytes:
    """Serialize RR3 track .pvs v2 spatial visibility table (magic=0x0FF1C1A1)."""
    n_meshes = len(mesh_aabbs_m3g)
    if n_meshes == 0:
        mesh_aabbs_m3g = [(np.array([-50.0, -5.0, -50.0]), np.array([50.0, 20.0, 50.0]))]
        n_meshes = 1

    # Convert to PVS 2D grid coordinates: px = m3g_x, pz = -m3g_z
    mins = np.array([[a[0], -b[2]] for a, b in mesh_aabbs_m3g], dtype=np.float64)
    maxs = np.array([[b[0], -a[2]] for a, b in mesh_aabbs_m3g], dtype=np.float64)
    centers = 0.5 * (mins + maxs)
    half_ext = 0.5 * (maxs - mins)
    radii = np.hypot(half_ext[:, 0], half_ext[:, 1])

    # Cap total grid cells strictly by BOTH 1024 cell ceiling AND max_bytes Switch RAM budget!
    max_cells_by_bytes = max(36, int((max_bytes - 4096) / max(64, n_meshes * 8)))
    max_cells = min(1024, max_cells_by_bytes)
    gx_min = int(math.floor(float(mins[:, 0].min()) / cell_size)) - 2
    gx_max = int(math.floor(float(maxs[:, 0].max()) / cell_size)) + 2
    gz_min = int(math.floor(float(mins[:, 1].min()) / cell_size)) - 2
    gz_max = int(math.floor(float(maxs[:, 1].max()) / cell_size)) + 2

    while (gx_max - gx_min + 1) * (gz_max - gz_min + 1) > max_cells and cell_size < 4096.0:
        cell_size *= 1.45
        gx_min = int(math.floor(float(mins[:, 0].min()) / cell_size)) - 2
        gx_max = int(math.floor(float(maxs[:, 0].max()) / cell_size)) + 2
        gz_min = int(math.floor(float(mins[:, 1].min()) / cell_size)) - 2
        gz_max = int(math.floor(float(maxs[:, 1].max()) / cell_size)) + 2

    cells: list[tuple[int, int]] = []
    ranges: list[tuple[int, int]] = []
    entries: list[tuple[int, int, int]] = []  # (mesh_idx, angle_mask, pixel_coverage_score)

    for cz in range(gz_min, gz_max + 1):
        c_min_z = cz * cell_size
        c_max_z = c_min_z + cell_size
        cell_z = c_min_z + 0.5 * cell_size
        for cx in range(gx_min, gx_max + 1):
            c_min_x = cx * cell_size
            c_max_x = c_min_x + cell_size
            cell_x = c_min_x + 0.5 * cell_size
            dx = np.maximum(0.0, np.abs(centers[:, 0] - cell_x) - half_ext[:, 0])
            dz = np.maximum(0.0, np.abs(centers[:, 1] - cell_z) - half_ext[:, 1])
            dist = np.hypot(dx, dz)
            vis = np.nonzero(dist <= view_radius)[0]
            if len(vis) == 0:
                continue
            # Calibrated coverage score matching stock RR3 PVS v2 (~190 * rad / dist).
            scores = np.clip(
                np.rint(190.0 * (radii[vis] + 4.0) / (dist[vis] + 6.0)),
                2,
                1200,
            ).astype(np.int64)
            # Keep enclosing/very-near ground meshes strongly visible
            near_mask = dist[vis] < 90.0
            scores[near_mask] = np.maximum(scores[near_mask], 95)
            mid_mask = dist[vis] < 320.0
            scores[mid_mask] = np.maximum(scores[mid_mask], 14)

            order = np.argsort(-scores, kind="stable")
            vis_sorted = vis[order]
            scores_sorted = scores[order]

            start = len(entries)
            cells.append((cx, cz))
            ranges.append((len(vis_sorted), start))
            for mi, sc in zip(vis_sorted.tolist(), scores_sorted.tolist()):
                d_m = float(dist[mi])
                r_m = float(radii[mi])
                if d_m <= cell_size * 1.35 or r_m >= d_m * 0.85:
                    mask = 0xFFFF
                else:
                    used = [False] * 16
                    full_hit = False
                    for bx in (c_min_x, c_max_x):
                        for bz in (c_min_z, c_max_z):
                            for mx in (float(mins[mi, 0]), float(maxs[mi, 0])):
                                for mz in (float(mins[mi, 1]), float(maxs[mi, 1])):
                                    ddx = mx - bx
                                    ddz = mz - bz
                                    if ddx * ddx + ddz * ddz < 0.01:
                                        full_hit = True
                                        break
                                    deg = math.degrees(math.atan2(-ddx, ddz)) % 360.0
                                    used[int(deg // 22.5) & 15] = True
                                if full_hit:
                                    break
                            if full_hit:
                                break
                        if full_hit:
                            break
                    if full_hit or not any(used):
                        mask = 0xFFFF
                    else:
                        best_s, best_l = 0, 16
                        for st_i in range(16):
                            if not used[st_i]:
                                continue
                            last_o = 0
                            for o in range(16):
                                if used[(st_i + o) & 15]:
                                    last_o = o
                            if last_o + 1 < best_l:
                                best_l = last_o + 1
                                best_s = st_i
                        if best_l >= 14:
                            mask = 0xFFFF
                        else:
                            mask = 0
                            for o in range(-1, best_l + 1):
                                mask |= 1 << ((best_s + o) & 15)
                entries.append((mi, mask, int(sc)))

    ncells = len(cells)
    offA = 0x20
    offB = offA + ncells * 8
    offC = offB + ncells * 8
    offS2 = offC + len(entries) * 8
    file_size = offS2 + 20

    out = bytearray(struct.pack("<IIfIIIII", 0x0FF1C1A1, 2, float(cell_size), ncells, offA, offB, offC, offS2))
    for cx, cz in cells:
        out += struct.pack("<ii", cx, cz)
    for cnt, st in ranges:
        out += struct.pack("<II", cnt, st)
    for mi, flg, d in entries:
        out += struct.pack("<IHH", mi, flg, d)
    out += struct.pack("<5I", 0, file_size, file_size, file_size, file_size)
    assert len(out) == file_size
    return bytes(out)


# ---------------------------------------------------------------------------
# Track gamemodes/*.evt Writer
# ---------------------------------------------------------------------------

def build_evt(
    grid_positions_m3g: Sequence[Sequence[float]],
    grid_yaws_deg: Sequence[float],
    intro_pos_m3g: Sequence[float] | None = None,
    intro_yaw_deg: float | None = None,
    location_type: str = "hatch-indy",
) -> bytes:
    """Serialize RR3 gamemodes/*.evt (22 grid slots + intro marker).

    Coordinate convention (verified against hatch-indy.evt):
      evt_x = +m3g_x, evt_y = -m3g_z, evt_z = +m3g_y (UP)
      yaw_deg = degrees(atan2(-fwd_x, fwd_y_evt)) = degrees(atan2(-fwd_x, -fwd_z_m3g))
    """
    out = bytearray()

    def write_rec(kvs: list[tuple[str, str]], m3g_p: Sequence[float], yaw: float) -> None:
        out.extend(struct.pack("<H", len(kvs)))
        for k, v in kvs:
            out.extend(k.encode("ascii") + b"\x00")
            out.extend(v.encode("ascii") + b"\x00")
        ex, ey, ez = float(m3g_p[0]), -float(m3g_p[2]), float(m3g_p[1])
        out.extend(struct.pack("<6f", ex, ey, ez, 0.0, 0.0, float(yaw)))

    n_in = len(grid_positions_m3g)
    assert n_in >= 1
    # Ensure 22 grid slots (extrapolate behind last slot if AC track has fewer than 22 AC_START dummies)
    slots_p = [np.asarray(p, dtype=np.float64) for p in grid_positions_m3g[:22]]
    slots_y = [float(y) for y in grid_yaws_deg[:22]]
    while len(slots_p) < 22:
        idx = len(slots_p)
        base_p = slots_p[-1]
        base_y = slots_y[-1]
        # Forward vector from yaw_deg: fwd_x = -sin(yaw), fwd_y_evt = cos(yaw) => fwd_z_m3g = -cos(yaw)
        rad = math.radians(base_y)
        fx, fz = -math.sin(rad), -math.cos(rad)
        rx, rz = -fz, fx
        lat = 2.0 if (idx % 2 == 0) else -2.0
        slots_p.append(base_p - np.array([fx * 5.0, 0.0, fz * 5.0]) + np.array([rx * lat, 0.0, rz * lat]))
        slots_y.append(base_y)

    # Emit gridPosition 22 down to 1 (matching hatch-indy.evt ordering)
    for rank in range(22, 0, -1):
        write_rec([("gridPosition", str(rank)), ("locationType", location_type)], slots_p[rank - 1], slots_y[rank - 1])

    ip = intro_pos_m3g if intro_pos_m3g is not None else slots_p[0]
    iy = intro_yaw_deg if intro_yaw_deg is not None else slots_y[0]
    write_rec([("locationType", location_type), ("intro", "0")], ip, iy)
    return bytes(out)


# ---------------------------------------------------------------------------
# Texture Decoding & .dxt.dds.z Encoding Pipeline
# ---------------------------------------------------------------------------

def decode_image_bytes(
    raw: bytes,
    filename_hint: str = "",
    texconv_path: pathlib.Path | None = None,
) -> Image.Image:
    """Decode embedded AC texture bytes (DDS including BC7/DX10, PNG, TGA, JPG) to RGBA Image."""
    if not raw:
        return Image.new("RGBA", (64, 64), (180, 180, 180, 255))
    try:
        with Image.open(io.BytesIO(raw)) as im:
            return im.convert("RGBA")
    except Exception:
        pass

    # Fallback: use DirectXTex texconv.exe for DX10 / BC7 / BC5 / BC4 DDS files
    tc = texconv_path or find_texconv()
    if tc and tc.is_file():
        ext = pathlib.Path(filename_hint).suffix.lower() if filename_hint else ".dds"
        if ext not in (".dds", ".tga", ".png", ".jpg", ".jpeg", ".bmp"):
            ext = ".dds"
        with tempfile.TemporaryDirectory(prefix="ac_dec_") as td:
            src = pathlib.Path(td) / f"in{ext}"
            src.write_bytes(raw)
            r = subprocess.run(
                [str(tc), "-ft", "png", "-f", "R8G8B8A8_UNORM", "-y", "-nologo", "-o", td, str(src)],
                capture_output=True,
                creationflags=_SUBPROCESS_NO_WINDOW,
            )
            out_png = pathlib.Path(td) / "in.png"
            if r.returncode == 0 and out_png.is_file():
                with Image.open(out_png) as im:
                    return im.convert("RGBA")

    return Image.new("RGBA", (64, 64), (160, 160, 160, 255))


def _nearest_pow2(v: int, min_dim: int = 16, max_dim: int = 2048) -> int:
    v = max(min_dim, min(max_dim, v))
    p = 1
    while p * 2 <= v:
        p *= 2
    if p < max_dim and (v - p) > (p * 2 - v):
        p *= 2
    return max(min_dim, min(max_dim, p))


def _pack_neutral_565(k5: np.ndarray) -> np.ndarray:
    """Pack a 5-bit grey level k5 (0..31) strictly onto the neutral RGB565 diagonal (r==b, |g-r|<=2)."""
    k = np.clip(k5, 0, 31).astype(np.uint16)
    g6 = (k << 1) | (k >> 4)
    return (k << 11) | (g6 << 5) | k


def _encode_neutral_dxt1_blocks(rgb_blocks: np.ndarray) -> np.ndarray:
    """Encode (N, 16, 3) float32 RGB blocks strictly onto the neutral RGB565 grey diagonal (zero green/purple chroma!)."""
    luma = rgb_blocks[:, :, 0] * 0.299 + rgb_blocks[:, :, 1] * 0.587 + rgb_blocks[:, :, 2] * 0.114
    l_min = luma.min(axis=1)
    l_max = luma.max(axis=1)
    k0 = np.clip(np.rint(l_max * 31.0 / 255.0), 0, 31).astype(np.int32)
    k1 = np.clip(np.rint(l_min * 31.0 / 255.0), 0, 31).astype(np.int32)
    flat = k0 <= k1
    # Keep 4-color opaque mode (c0 > c1) without ever shifting onto a non-grey hue!
    # For flat blocks: if k0 > 0, use (k0, k0-1) with sel=0; if k0 == 0, use (1, 0) with sel=1.
    k1_adj = np.where(flat & (k0 > 0), k0 - 1, k1)
    k0_adj = np.where(flat & (k0 == 0), 1, k0)
    e0 = _pack_neutral_565(k0_adj)
    e1 = _pack_neutral_565(k1_adj)
    v0 = (k0_adj.astype(np.float32) * 255.0 / 31.0)[:, None]
    v1 = (k1_adj.astype(np.float32) * 255.0 / 31.0)[:, None]
    span = np.maximum(v0 - v1, 1e-4)
    t = np.clip((luma - v1) / span, 0.0, 1.0)
    q = np.clip(np.rint(t * 3.0), 0, 3).astype(np.uint32)
    # Flat blocks: exact solid neutral level (sel 0 for k0>0, sel 1 for k0==0)
    q = np.where((flat & (k0 > 0))[:, None], np.uint32(3), q)
    q = np.where((flat & (k0 == 0))[:, None], np.uint32(0), q)
    lut = np.array([1, 3, 2, 0], dtype=np.uint32)
    sels = lut[q]
    bits = np.zeros(len(rgb_blocks), dtype=np.uint32)
    for i in range(16):
        bits |= sels[:, i] << (2 * i)
    blk = np.empty((len(rgb_blocks), 8), dtype=np.uint8)
    blk[:, 0] = e0 & 0xFF
    blk[:, 1] = e0 >> 8
    blk[:, 2] = e1 & 0xFF
    blk[:, 3] = e1 >> 8
    blk[:, 4] = bits & 0xFF
    blk[:, 5] = (bits >> 8) & 0xFF
    blk[:, 6] = (bits >> 16) & 0xFF
    blk[:, 7] = (bits >> 24) & 0xFF
    return blk


def _neutralize_dxt1_grey_blocks(dds_bytes: bytes, src_im: Image.Image) -> bytes:
    """Eliminate DXT1 RGB565 green/purple chroma dithering on neutral grey 4x4 blocks across all mip levels.

    DirectXTex `texconv -f DXT1 -bc x` intentionally pairs green `(r, g+1, b)` and magenta `(r+1, g, b+1)`
    RGB565 endpoints on dark neutral asphalt to chase 0.5-step luminance precision, creating visible green/purple
    camouflage blotches under high-contrast racing shaders. Re-encoding ONLY low-chroma blocks
    (`max(R,G,B) - min(R,G,B) <= 14`) onto the exact neutral RGB565 diagonal preserves 100% of texconv's
    quality on colored textures while guaranteeing zero green/purple blocks on grey asphalt & concrete.
    """
    if len(dds_bytes) < 128 or dds_bytes[:4] != b"DDS " or dds_bytes[84:88] != b"DXT1":
        return dds_bytes
    h, w = struct.unpack_from("<II", dds_bytes, 12)
    mips = max(1, struct.unpack_from("<I", dds_bytes, 28)[0])
    out = bytearray(dds_bytes)
    rgb_im = src_im.convert("RGB")
    if rgb_im.size != (w, h):
        rgb_im = rgb_im.resize((w, h), Image.Resampling.LANCZOS)
    off = 128
    cw, ch = w, h
    for _ in range(mips):
        bw, bh = max(1, (cw + 3) // 4), max(1, (ch + 3) // 4)
        sz = bw * bh * 8
        if off + sz > len(out):
            break
        mip_im = rgb_im if (cw == w and ch == h) else rgb_im.resize((cw, ch), Image.Resampling.LANCZOS)
        arr = np.asarray(mip_im, dtype=np.uint8)
        pw, ph = bw * 4, bh * 4
        if arr.shape[0] < ph or arr.shape[1] < pw:
            pad = np.empty((ph, pw, 3), dtype=np.uint8)
            pad[: arr.shape[0], : arr.shape[1]] = arr
            if arr.shape[0] < ph:
                pad[arr.shape[0] :, : arr.shape[1]] = arr[-1:, :, :]
            if arr.shape[1] < pw:
                pad[:, arr.shape[1] :] = pad[:, arr.shape[1] - 1 : arr.shape[1], :]
            arr = pad
        blocks = arr.reshape(bh, 4, bw, 4, 3).transpose(0, 2, 1, 3, 4).reshape(-1, 16, 3)
        chroma = blocks.max(axis=2).astype(np.int16) - blocks.min(axis=2).astype(np.int16)
        # Neutral grey block: 90th-percentile pixel chroma <= 14 AND max pixel chroma <= 20
        is_grey = (np.percentile(chroma, 90, axis=1) <= 14.0) & (chroma.max(axis=1) <= 20)
        if np.any(is_grey):
            blk_view = np.frombuffer(out, dtype=np.uint8, count=sz, offset=off).reshape(-1, 8).copy()
            blk_view[is_grey] = _encode_neutral_dxt1_blocks(blocks[is_grey].astype(np.float32))
            out[off : off + sz] = blk_view.tobytes()
        off += sz
        if cw == 1 and ch == 1:
            break
        cw = max(1, cw // 2)
        ch = max(1, ch // 2)
    return bytes(out)


def _numpy_encode_dxt(rgba: np.ndarray, fmt: str = "DXT1") -> bytes:
    """Pure-NumPy fast DXT1/DXT5 encoder fallback (used only when texconv.exe is absent)."""
    h, w, _ = rgba.shape
    assert w % 4 == 0 and h % 4 == 0
    bw, bh = w // 4, h // 4
    blocks = rgba.reshape(bh, 4, bw, 4, 4).transpose(0, 2, 1, 3, 4).reshape(-1, 16, 4)
    rgb = blocks[:, :, :3].astype(np.float32)

    # Use actual darkest/brightest pixels by luminance as endpoints (avoids inventing fake RGB box corners!)
    luma = rgb[:, :, 0] * 0.299 + rgb[:, :, 1] * 0.587 + rgb[:, :, 2] * 0.114
    idx_min = np.argmin(luma, axis=1)
    idx_max = np.argmax(luma, axis=1)
    arange_b = np.arange(len(blocks))
    c_min = rgb[arange_b, idx_min]
    c_max = rgb[arange_b, idx_max]

    def to_565(c: np.ndarray) -> np.ndarray:
        r = np.clip(np.rint(c[:, 0] * 31.0 / 255.0), 0, 31).astype(np.uint16)
        g = np.clip(np.rint(c[:, 1] * 63.0 / 255.0), 0, 63).astype(np.uint16)
        b = np.clip(np.rint(c[:, 2] * 31.0 / 255.0), 0, 31).astype(np.uint16)
        return (r << 11) | (g << 5) | b

    e0 = to_565(c_max)
    e1 = to_565(c_min)
    # Ensure e0 > e1 for 4-color opaque DXT1 mode
    eq = e0 == e1
    swap = e0 < e1
    if np.any(swap):
        t = e0[swap].copy()
        e0[swap] = e1[swap]
        e1[swap] = t
        tc = c_max[swap].copy()
        c_max[swap] = c_min[swap]
        c_min[swap] = tc
    # For flat colored blocks: step green channel (+32) instead of blue (+1) and force selector 1 (exact original color)
    e0 = np.where(eq & (e0 < 0xFFDF), e0 + 32, np.where(eq & (e0 < 0xFFFF), e0 + 1, e0))

    # Project pixels onto axis (c_max - c_min) -> selector 0..3 (DXT order: 0=c0, 2=2/3c0+1/3c1, 3=1/3c0+2/3c1, 1=c1)
    axis = c_max - c_min  # (B, 3)
    denom = np.sum(axis * axis, axis=1, keepdims=True)  # (B, 1)
    proj = np.sum((rgb - c_min[:, None, :]) * axis[:, None, :], axis=2) / np.maximum(denom, 1e-6)
    # proj=1 -> c_max (sel 0), proj=0 -> c_min (sel 1)
    q = np.clip(np.rint(proj * 3.0), 0, 3).astype(np.uint32)
    q = np.where(eq[:, None], np.uint32(0), q)
    lut = np.array([1, 3, 2, 0], dtype=np.uint32)
    sels = lut[q]
    bits = np.zeros(len(blocks), dtype=np.uint32)
    for i in range(16):
        bits |= sels[:, i] << (2 * i)

    color_blk = np.empty((len(blocks), 8), dtype=np.uint8)
    color_blk[:, 0] = e0 & 0xFF
    color_blk[:, 1] = e0 >> 8
    color_blk[:, 2] = e1 & 0xFF
    color_blk[:, 3] = e1 >> 8
    color_blk[:, 4] = bits & 0xFF
    color_blk[:, 5] = (bits >> 8) & 0xFF
    color_blk[:, 6] = (bits >> 16) & 0xFF
    color_blk[:, 7] = (bits >> 24) & 0xFF

    # Lock neutral grey blocks strictly onto the RGB565 greyscale diagonal (zero green/purple chroma noise!)
    chroma = blocks[:, :, :3].max(axis=2).astype(np.int16) - blocks[:, :, :3].min(axis=2).astype(np.int16)
    is_grey = (np.percentile(chroma, 90, axis=1) <= 14.0) & (chroma.max(axis=1) <= 20)
    if np.any(is_grey):
        color_blk[is_grey] = _encode_neutral_dxt1_blocks(rgb[is_grey])

    if fmt == "DXT1":
        return color_blk.tobytes()

    # DXT5 alpha block: a0, a1 + 48-bit 3-bit indices
    alpha = blocks[:, :, 3].astype(np.float32)
    a0 = np.clip(np.rint(alpha.max(axis=1)), 0, 255).astype(np.uint8)
    a1 = np.clip(np.rint(alpha.min(axis=1)), 0, 255).astype(np.uint8)
    a0 = np.where(a0 == a1, np.minimum(255, a0.astype(np.int32) + 1).astype(np.uint8), a0)
    span = np.maximum(a0.astype(np.float32) - a1.astype(np.float32), 1.0)
    aq = np.clip(np.rint((a0[:, None].astype(np.float32) - alpha) * 7.0 / span[:, None]), 0, 7).astype(np.uint64)
    # DXT5 alpha selector order: 0=a0, 2..7=interp, 1=a1
    alut = np.array([0, 2, 3, 4, 5, 6, 7, 1], dtype=np.uint64)
    asels = alut[aq]
    abits = np.zeros(len(blocks), dtype=np.uint64)
    for i in range(16):
        abits |= asels[:, i] << np.uint64(3 * i)

    out_blk = np.empty((len(blocks), 16), dtype=np.uint8)
    out_blk[:, 0] = a0
    out_blk[:, 1] = a1
    for b_i in range(6):
        out_blk[:, 2 + b_i] = ((abits >> np.uint64(8 * b_i)) & np.uint64(0xFF)).astype(np.uint8)
    out_blk[:, 8:16] = color_blk
    return out_blk.tobytes()


def resize_rgba_unpremultiplied(
    img: Image.Image,
    size: tuple[int, int],
    resample=Image.Resampling.LANCZOS,
) -> Image.Image:
    """Resize an RGBA image WITHOUT Pillow's premultiplied-alpha RGB wiping.

    Pillow's Image.resize() on RGBA premultiplies RGB by Alpha before filtering, which wipes RGB
    to (0,0,0) wherever Alpha == 0 (catastrophic for AC ksMultilayer txMask where A is the 4th
    independent weight channel, and causes dark fringes on DXT5 cutout foliage/fences/grass!).
    """
    if img.mode != "RGBA":
        img = img.convert("RGBA")
    if img.size == size:
        return img
    rgb = img.convert("RGB").resize(size, resample)
    a = img.getchannel("A").resize(size, resample)
    r, g, b = rgb.split()
    return Image.merge("RGBA", (r, g, b, a))


def _build_dds_fallback(img: Image.Image, fmt: str = "DXT1") -> bytes:
    """Build a complete mipmapped DDS file using pure-NumPy DXT encoder."""
    im = img.convert("RGBA" if fmt == "DXT5" else "RGB")
    w, h = im.size
    mips: list[bytes] = []
    cur = im
    cw, ch = w, h
    while True:
        if fmt == "DXT5":
            cur_pad = resize_rgba_unpremultiplied(cur, (max(4, cw), max(4, ch)), Image.Resampling.LANCZOS)
        else:
            cur_pad = cur.resize((max(4, cw), max(4, ch)), Image.Resampling.LANCZOS).convert("RGBA")
        arr = np.asarray(cur_pad, dtype=np.uint8)
        mips.append(_numpy_encode_dxt(arr, fmt))
        if cw <= 4 and ch <= 4:
            break
        cw = max(1, cw // 2)
        ch = max(1, ch // 2)
        cur = resize_rgba_unpremultiplied(im, (cw, ch), Image.Resampling.LANCZOS) if fmt == "DXT5" else im.resize((cw, ch), Image.Resampling.LANCZOS)

    fourcc = b"DXT5" if fmt == "DXT5" else b"DXT1"
    bsz = 16 if fmt == "DXT5" else 8
    pitch = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * bsz
    # DDS_HEADER (124 bytes) + "DDS " (4 bytes)
    flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000
    pf = struct.pack("<II4sIIIII", 32, 0x4, fourcc, 0, 0, 0, 0, 0)
    hdr = (
        b"DDS "
        + struct.pack("<IIIIIII", 124, flags, h, w, pitch, 0, len(mips))
        + b"\x00" * 44
        + pf
        + struct.pack("<IIIII", 0x401008, 0, 0, 0, 0)
    )
    return hdr + b"".join(mips)


def encode_image_to_z_dds(
    img: Image.Image,
    fmt: str = "DXT1",
    max_dim: int = 1024,
    target_size: tuple[int, int] | None = None,
    texconv_path: pathlib.Path | None = None,
    zlib_level: int = 6,
) -> bytes:
    """Convert PIL Image to power-of-2 mipmapped DXT1/DXT5 DDS wrapped in RR3 .dxt.dds.z format."""
    im = img.convert("RGBA" if fmt == "DXT5" else "RGB")
    if target_size is not None:
        tw, th = target_size
    else:
        tw = _nearest_pow2(im.width, min_dim=16, max_dim=max_dim)
        th = _nearest_pow2(im.height, min_dim=16, max_dim=max_dim)
    if im.size != (tw, th):
        if fmt == "DXT5":
            im = resize_rgba_unpremultiplied(im, (tw, th), Image.Resampling.LANCZOS)
        else:
            im = im.resize((tw, th), Image.Resampling.LANCZOS)

    tc = texconv_path if texconv_path is not None else find_texconv()
    dds_bytes: bytes | None = None
    if tc and tc.is_file():
        with tempfile.TemporaryDirectory(prefix="rr3_enc_") as td:
            png_p = pathlib.Path(td) / "tex.png"
            dds_p = pathlib.Path(td) / "tex.dds"
            im.save(png_p, compress_level=1)
            r = subprocess.run(
                [
                    str(tc), "-f", fmt, "-bc", "x", "-m", "0", "-if", "FANT",
                    "-ft", "dds", "-y", "-nologo", "-o", td, str(png_p),
                ],
                capture_output=True,
                creationflags=_SUBPROCESS_NO_WINDOW,
            )
            if r.returncode == 0 and dds_p.is_file():
                dds_bytes = dds_p.read_bytes()
                if fmt == "DXT1":
                    dds_bytes = _neutralize_dxt1_grey_blocks(dds_bytes, im)

    if dds_bytes is None:
        dds_bytes = _build_dds_fallback(im, fmt=fmt)

    return struct.pack("<I", len(dds_bytes)) + zlib.compress(dds_bytes, zlib_level)


def encode_solid_z_dds(
    rgba: tuple[int, int, int, int],
    size: int = 64,
    fmt: str = "DXT1",
    texconv_path: pathlib.Path | None = None,
) -> bytes:
    """Generate a uniform solid-color .dxt.dds.z (e.g., neutral white lightmaps/shadowmaps)."""
    im = Image.new("RGBA", (size, size), rgba)
    return encode_image_to_z_dds(im, fmt=fmt, target_size=(size, size), texconv_path=texconv_path)


def encode_sun_lut_lightmap_z_dds(
    size: int = 64,
    shadow_rgb: tuple[int, int, int] = (72, 78, 90),
    mid_rgb: tuple[int, int, int] = (114, 114, 110),
    sun_rgb: tuple[int, int, int] = (138, 134, 124),
    fmt: str = "DXT1",
    texconv_path: pathlib.Path | None = None,
) -> bytes:
    """Generate a 1D directional sun-shading lightmap LUT calibrated for RR3's `lightMap * 2.0` shader.

    RR3 track shaders evaluate `#define getColourFromLightmap(lm) (lm * 2.0)` so RGB=128 corresponds
    to 1.0x neutral daylight (stock Brands Hatch sprites_0 mean is ~[89, 90, 81]).
    Encoding `u in [0..1]` as a smooth cool-shadow -> neutral-daylight -> warm-sun ramp lets per-vertex
    `uv1.x = f(dot(N, sunDir))` produce natural 3D sun/shade relief without 2x overexposure blowout.
    """
    u = np.linspace(0.0, 1.0, size, dtype=np.float32)
    s0 = np.array(shadow_rgb, dtype=np.float32)
    s1 = np.array(mid_rgb, dtype=np.float32)
    s2 = np.array(sun_rgb, dtype=np.float32)
    ramp = np.empty((size, 3), dtype=np.float32)
    lo = u <= 0.5
    t_lo = (u[lo] / 0.5)[:, None]
    t_hi = ((u[~lo] - 0.5) / 0.5)[:, None]
    ramp[lo] = s0[None, :] * (1.0 - t_lo) + s1[None, :] * t_lo
    ramp[~lo] = s1[None, :] * (1.0 - t_hi) + s2[None, :] * t_hi
    grid = np.broadcast_to(ramp[None, :, :], (size, size, 3))
    im = Image.fromarray(np.clip(np.rint(grid), 0, 255).astype(np.uint8), mode="RGB")
    return encode_image_to_z_dds(im, fmt=fmt, target_size=(size, size), texconv_path=texconv_path)


def build_shadows_bin(
    world_size_m: float = 4096.0,
    grid_dim: int = 4,
    num_textures: int = 1,
) -> bytes:
    """Serialize an RR3 track shadowMaps/shadows.bin v2 grid covering the full world AABB.

    Format verified from libRealRacing3.so (0xc96c5c..0xc9732c):
      magic(0xFEFEFEFE), version(2), world_size_m(f32), grid_dim(u32, 1..64),
      shadow_y_param(f32=4.0), num_levels(u32=1),
      level[0]: max_y(f32=9999.0), num_textures(u32), num_tiles(u32=grid_dim^2),
      tiles[]: (gx, gz, tex_idx=0, channel=0) for all gx, gz in 0..grid_dim-1.

    Populating all grid_dim^2 tiles (including tile (0,0) which RR3 clamps out-of-bounds
    queries to) guarantees cars and cockpits receive full `shadowMap = 1.0` daylight everywhere.
    """
    gd = max(1, min(64, int(grid_dim)))
    ntex = max(1, int(num_textures))
    out = bytearray()
    out += struct.pack("<IIfIfI", 0xFEFEFEFE, 2, float(world_size_m), gd, 4.0, 1)
    out += struct.pack("<fII", 9999.0, ntex, gd * gd)
    for gz in range(gd):
        for gx in range(gd):
            out += struct.pack("<IIII", gx, gz, 0, 0)
    return bytes(out)


def encode_shadow_bin_z_dds(
    rgba: tuple[int, int, int, int],
    num_chunks: int = 128,
    size: int = 32,
    fmt: str = "DXT1",
    texconv_path: pathlib.Path | None = None,
) -> bytes:
    """Generate an RR3 vehicle shadow-atlas .dxt.dds.z.bin (N sequential [uint32 len][z_dds] chunks)."""
    z_dds = encode_solid_z_dds(rgba, size=size, fmt=fmt, texconv_path=texconv_path)
    chunk = struct.pack("<I", len(z_dds)) + z_dds
    return chunk * int(num_chunks)
