#!/usr/bin/env python3
"""Assetto Corsa (AC) Car Mod -> Real Racing 3 (Nintendo Switch) Car Mod Converter.

Converts any AC car folder (or standalone .kn5) into a plug-and-play RR3 Switch
mod package under:
  <out_dir>/mods/cars/<mod_id>/
    mod.json
    files/.depot/vehicles/<donor>/...

Supports:
  - AC .kn5 v5 & v6 models + embedded DDS/BC7/PNG/TGA textures + skins/ overrides
  - Encrypted data.acd & unpacked data/ (lods.ini, car.ini, suspensions.ini, tyres.ini, lights.ini)
  - Automatic AC -> RR3 coordinate transform (-x, y, -z) & winding correction
  - Auto-grounding so tires sit flush on Y = 0.000m
  - Multi-material texture atlas packing per RR3 material slot (ext, misc, lights, cab, int, sw, wheel)
  - Exact normalized left-wheel extraction into _shared.m3g (radius=0.300m, outer face X=0.0)
  - Exact .points & _int.points v2 hub/light/driver/steering wheel calibration
  - Automatic vertex welding & detail-preserving clustering strictly <= 24,000 verts/mesh
"""

from __future__ import annotations

import argparse
import datetime
import json
import math
import os
import pathlib
import re
import shutil
import struct
import sys
import zlib
from dataclasses import dataclass, field
from typing import Any

import numpy as np
from PIL import Image, ImageDraw, ImageEnhance, ImageFilter, ImageOps

# Ensure sibling imports work whether invoked as script or module
_TOOLS_DIR = pathlib.Path(__file__).resolve().parent
if str(_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOLS_DIR))

import ac_kn5
import ac_kn5_csp
import rr3_m3g_io as m3g


# Curated RR3 donor car presets (known exact livery/color variant filenames from depot)
DONOR_CAR_PRESETS: dict[str, dict[str, Any]] = {
    "2000_nissan_silvias15": {
        "display": "Nissan Silvia (S15) [Starter / Street]",
        "liveries": [
            "2000_nissan_silvias15_ext_active_red.dxt.dds.z",
            "2000_nissan_silvias15_ext_black_pearl.dxt.dds.z",
            "2000_nissan_silvias15_ext_brilliant_blue.dxt.dds.z",
            "2000_nissan_silvias15_ext_lightning_yellow.dxt.dds.z",
            "2000_nissan_silvias15_ext_pearl_white.dxt.dds.z",
            "2000_nissan_silvias15_ext_pewter.dxt.dds.z",
            "2000_nissan_silvias15_ext_sonic_silver.dxt.dds.z",
            "2000_nissan_silvias15_ext_white.dxt.dds.z",
        ],
        "extra_m3gs": ["f", "g", "h"],
        "extra_wheel_variants": [],
        "extra_cab_variants": [],
        "extra_int_variants": [],
    },
    "2018_porsche_911_gt3_rs": {
        "display": "Porsche 911 GT3 RS (2018) [Track / Sports]",
        "liveries": [
            "2018_porsche_911_gt3_rs_ext.dxt.dds.z",
            "2018_porsche_911_gt3_rs_ext_black.dxt.dds.z",
            "2018_porsche_911_gt3_rs_ext_lava_orange.dxt.dds.z",
            "2018_porsche_911_gt3_rs_ext_miami_blue.dxt.dds.z",
            "2018_porsche_911_gt3_rs_ext_white.dxt.dds.z",
            "2018_porsche_911_gt3_rs_ext_yellow.dxt.dds.z",
        ],
        "extra_m3gs": ["f", "g", "h"],
        "extra_wheel_variants": ["black", "gold"],
        "extra_cab_variants": ["black"],
        "extra_int_variants": ["green"],
    },
    "2018_ferrari_488_gt3": {
        "display": "Ferrari 488 GT3 [GT3 / Race]",
        "liveries": [
            "2018_ferrari_488_gt3_ext_51.dxt.dds.z",
            "2018_ferrari_488_gt3_ext_63.dxt.dds.z",
            "2018_ferrari_488_gt3_ext_64.dxt.dds.z",
            "2018_ferrari_488_gt3_ext_71.dxt.dds.z",
            "2018_ferrari_488_gt3_ext_83.dxt.dds.z",
        ],
        "extra_m3gs": ["f", "g", "h"],
        "extra_wheel_variants": [],
        "extra_cab_variants": [],
        "extra_int_variants": [],
    },
    "2019_porsche_911_gt2_rs_clubsport": {
        "display": "Porsche 911 GT2 RS Clubsport [GT / Prototype]",
        "liveries": [
            "2019_porsche_911_gt2_rs_clubsport_ext.dxt.dds.z",
            "2019_porsche_911_gt2_rs_clubsport_ext_22.dxt.dds.z",
        ],
        "extra_m3gs": ["f", "g", "h"],
        "extra_wheel_variants": [],
        "extra_cab_variants": [],
        "extra_int_variants": [],
    },
}

DEFAULT_DONOR_CAR = "2000_nissan_silvias15"


def sanitize_mod_id(name: str) -> str:
    s = re.sub(r"[^a-zA-Z0-9_\-]+", "_", name.strip().lower()).strip("_")
    return s[:44] or "ac_car_mod"


def _node_name_stem(name_l: str) -> str:
    """Normalize trailing Blender/3DS auto-numbering (e.g. 'grillealpha9_geo_loda.086' -> 'grillealpha9_geo_loda')."""
    return re.sub(r"(?:[.\-_\s]*\d+)+$", "", name_l).strip("._- ")


# ---------------------------------------------------------------------------
# Mesh Geometry Helpers (Weld, Cluster Decimate, Transform)
# ---------------------------------------------------------------------------

@dataclass
class SubMeshData:
    positions: np.ndarray   # (N, 3) float32 RR3 meters
    normals: np.ndarray     # (N, 3) float32
    uvs: np.ndarray         # (N, 2) float32
    indices: np.ndarray     # (3*T,) uint32
    tex_key: str            # material/texture grouping key for atlas packing
    name: str = ""
    is_rear_brake: bool = False
    is_priority_tex: bool = False
    mat_name: str = ""
    is_alpha: bool = False
    pbr_uv1: tuple[float, float] = (0.5, 0.5)


def ac_to_rr3_mesh(node: ac_kn5.Kn5MeshNode) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Transform AC KN5 mesh node into RR3 world space (-x, y, -z) with valid CCW winding."""
    if not np.all(np.isfinite(node.world_matrix)):
        return (
            np.zeros((0, 3), dtype=np.float32),
            np.zeros((0, 3), dtype=np.float32),
            np.zeros((0, 2), dtype=np.float32),
            np.zeros(0, dtype=np.uint32),
        )
    pw, nw = node.world_geometry()
    # 180 deg Y rotation: (x, y, z) -> (-x, y, -z), det = +1
    pos_rr3 = np.empty_like(pw)
    pos_rr3[:, 0] = -pw[:, 0]
    pos_rr3[:, 1] = pw[:, 1]
    pos_rr3[:, 2] = -pw[:, 2]

    nrm_rr3 = np.empty_like(nw)
    nrm_rr3[:, 0] = -nw[:, 0]
    nrm_rr3[:, 1] = nw[:, 1]
    nrm_rr3[:, 2] = -nw[:, 2]

    idx = node.indices.astype(np.uint32).copy()
    tri_cnt = len(idx) // 3
    idx = idx[: tri_cnt * 3]
    if node.has_negative_det and tri_cnt > 0:
        t = idx.reshape(-1, 3)
        t[:, [1, 2]] = t[:, [2, 1]]
        idx = t.reshape(-1)
    uv = node.uvs.astype(np.float32).copy()
    if not np.all(np.isfinite(pos_rr3)):
        valid_v = np.all(np.isfinite(pos_rr3), axis=1)
        if tri_cnt > 0:
            t = idx.reshape(-1, 3)
            keep_t = valid_v[t[:, 0]] & valid_v[t[:, 1]] & valid_v[t[:, 2]]
            idx = t[keep_t].reshape(-1)
        pos_rr3 = np.nan_to_num(pos_rr3, nan=0.0, posinf=0.0, neginf=0.0)
    if not np.all(np.isfinite(nrm_rr3)):
        nrm_rr3 = np.nan_to_num(nrm_rr3, nan=0.0, posinf=0.0, neginf=0.0)
    if not np.all(np.isfinite(uv)):
        uv = np.nan_to_num(uv, nan=0.0, posinf=0.0, neginf=0.0)
    return pos_rr3, nrm_rr3, uv, idx


def cluster_decimate_mesh(
    positions: np.ndarray,
    normals: np.ndarray,
    uvs: np.ndarray,
    indices: np.ndarray,
    max_verts: int = 24000,
    max_stretch_ratio: float = 0.0,
    max_stretch_pad: float = 3.0,
    max_cell: float = 0.0,
    allow_area_prune: bool = True,
    watertight_ground: bool = False,
    group_ids: np.ndarray | None = None,
    uv1: np.ndarray | None = None,
    uv_local: np.ndarray | None = None,
    focus_mask: np.ndarray | None = None,
):
    """Fast UV-and-normal-aware vertex welding & progressive grid clustering.

    When max_stretch_ratio > 0 (used on track meshes), compares every surviving triangle's
    post-decimation max edge directly 1-to-1 against its OWN pre-decimation max edge and drops
    any triangle stretched by coarse vertex welding (eliminating sky shards & spiked fences!).
    When max_cell > 0, never welds across cells wider than max_cell meters; if vertex count
    still exceeds max_verts at max_cell, cleanly prioritizes largest-area triangles so iconic
    grandstands, roofs, and walls stay razor-sharp without melting into jagged spikes!
    When uv1 is provided, returns a 5-tuple (pos, nrm, uv, idx, uv1) preserving exact per-group
    material tags; otherwise returns the standard 4-tuple (pos, nrm, uv, idx).
    """
    pos = np.asarray(positions, dtype=np.float32).reshape(-1, 3)
    nrm = np.asarray(normals, dtype=np.float32).reshape(-1, 3)
    uv = np.asarray(uvs, dtype=np.float32).reshape(-1, 2)
    uv1_a = np.asarray(uv1, dtype=np.float32).reshape(-1, 2) if uv1 is not None else None
    uvl_a = np.asarray(uv_local, dtype=np.float32).reshape(-1, 2) if uv_local is not None else None
    fmask_a = np.asarray(focus_mask, dtype=bool).reshape(-1) if focus_mask is not None else None
    idx = np.asarray(indices, dtype=np.uint32).reshape(-1)
    tri_cnt = len(idx) // 3
    if tri_cnt == 0 or len(pos) < 3:
        if uv1_a is not None:
            return pos[:0], nrm[:0], uv[:0], idx[:0], uv1_a[:0]
        return pos[:0], nrm[:0], uv[:0], idx[:0]
    tris = idx[: tri_cnt * 3].reshape(-1, 3)

    # First compact to referenced vertices only
    used, inv_used = np.unique(tris, return_inverse=True)
    pos = pos[used]
    nrm = nrm[used]
    uv = uv[used]
    if uv1_a is not None:
        uv1_a = uv1_a[used]
    if uvl_a is not None:
        uvl_a = uvl_a[used]
    if fmask_a is not None:
        fmask_a = fmask_a[used]
    gid = np.asarray(group_ids, dtype=np.int64).reshape(-1)[used] if group_ids is not None else None
    tris = inv_used.reshape(-1, 3).astype(np.uint32)
    if len(pos) <= max_verts:
        if uv1_a is not None:
            return pos, nrm, uv, tris.reshape(-1), uv1_a
        return pos, nrm, uv, tris.reshape(-1)

    orig_e: np.ndarray | None = None
    span = float(np.max(pos.max(axis=0) - pos.min(axis=0)))
    if max_stretch_ratio > 0.0:
        oe1 = np.linalg.norm(pos[tris[:, 1]] - pos[tris[:, 0]], axis=1)
        oe2 = np.linalg.norm(pos[tris[:, 2]] - pos[tris[:, 1]], axis=1)
        oe3 = np.linalg.norm(pos[tris[:, 0]] - pos[tris[:, 2]], axis=1)
        orig_e = np.maximum(np.maximum(oe1, oe2), oe3)
        if span >= 25.0:
            med_e = float(np.median(orig_e)) if len(orig_e) else 1.0
            cell = max(0.02, min(span / 400.0, max(0.08, med_e * 0.40)))
        else:
            cell = max(0.0015, span / 640.0)
    else:
        cell = max(0.0015, span / 640.0)
    if max_cell > 0.0:
        cell = min(cell, max_cell)
    bmin = pos.min(axis=0)

    def _ret(rp, rn, ruv, ri, ruv1=None):
        if uv1_a is not None:
            return rp, rn, ruv, ri, (ruv1 if ruv1 is not None else np.zeros((len(rp), 2), dtype=np.float32))
        return rp, rn, ruv, ri

    def _area_prune_to_budget(
        ap: np.ndarray, an: np.ndarray, auv: np.ndarray, atris: np.ndarray, cap: int, auv1: np.ndarray | None = None
    ):
        if len(atris) == 0:
            return _ret(ap[:0], an[:0], auv[:0], np.zeros(0, dtype=np.uint32), auv1[:0] if auv1 is not None else None)
        u_cur, inv_cur = np.unique(atris, return_inverse=True)
        if len(u_cur) <= cap:
            return _ret(ap[u_cur], an[u_cur], auv[u_cur], inv_cur.ravel().astype(np.uint32), auv1[u_cur] if auv1 is not None else None)
        # Preserve largest-area triangles (major roofs, walls, canopies, barriers) and drop micro-clutter
        e1 = ap[atris[:, 1]] - ap[atris[:, 0]]
        e2 = ap[atris[:, 2]] - ap[atris[:, 0]]
        areas = np.linalg.norm(np.cross(e1, e2), axis=1)
        order = np.argsort(areas)[::-1]
        sorted_t = atris[order]
        # Binary search largest prefix of largest-area triangles whose unique vertex count <= cap
        lo = 1
        hi = len(sorted_t)
        while hi - lo > 32:
            mid = (lo + hi) // 2
            if len(np.unique(sorted_t[:mid])) <= cap:
                lo = mid
            else:
                hi = mid
        sel_t = sorted_t[:lo]
        u2, inv2 = np.unique(sel_t, return_inverse=True)
        return _ret(ap[u2], an[u2], auv[u2], inv2.ravel().astype(np.uint32), auv1[u2] if auv1 is not None else None)

    # Exact 2-stage smooth watertight solver for tile-isolated car decimation (`gid` + `allow_area_prune=False` + `max_cell=0`):
    # Uses 6-direction dominant-axis hemisphere `n_dom` (+X,-X,+Y,-Y,+Z,-Z) in BOTH clustering AND pure-spatial
    # `sp_avg_p` position locking:
    # - Unlike 8-octant `qn`, `n_dom` NEVER splits gently curved headliners/dashboards along x=0/z=0 normal crossings!
    # - Unlike `use_nrm=False`, `n_dom` NEVER welds front (+Z) and back (-Z) faces of thin 2..8mm 3D leather/chrome
    #   shells together (eliminating coplanar Z-fighting, (+N)+(-N)=0 normal cancellation & crumpled tin-foil facets!).
    # - Pure-spatial `sp_avg_p` keyed on `(qx, qy, qz, n_dom[, fmask])` guarantees 0.000mm seam gap across material-tile
    #   and UV-bin boundaries on same-facing surfaces (zero sky holes!) while keeping opposite faces strictly separated!
    if gid is not None and not allow_area_prune and max_cell == 0.0 and not watertight_ground:
        uv_src = uvl_a if uvl_a is not None else uv
        _abs_n = np.abs(nrm)
        _dom_ax = np.argmax(_abs_n, axis=1).astype(np.int64)
        _dom_val = nrm[np.arange(len(nrm)), _dom_ax]
        n_dom = (_dom_ax * 2 + (_dom_val >= 0.0).astype(np.int64)).astype(np.int64)
        _is_compact_part = span <= 0.65  # Steering wheels & small assemblies keep tighter UV bins (6 -> 4)

        def _eval_car_grid(c_val: float, ub: float, use_nrm_mode: int):
            if fmask_a is not None:
                v_c = np.where(fmask_a, c_val, c_val * 2.40).astype(np.float32)
                qx_c = np.rint((pos[:, 0] - bmin[0]) / v_c).astype(np.int64)
                qy_c = np.rint((pos[:, 1] - bmin[1]) / v_c).astype(np.int64)
                qz_c = np.rint((pos[:, 2] - bmin[2]) / v_c).astype(np.int64)
            else:
                qx_c = np.rint((pos[:, 0] - bmin[0]) / c_val).astype(np.int64)
                qy_c = np.rint((pos[:, 1] - bmin[1]) / c_val).astype(np.int64)
                qz_c = np.rint((pos[:, 2] - bmin[2]) / c_val).astype(np.int64)
            cols_c = [qx_c, qy_c, qz_c, gid]
            if use_nrm_mode >= 1:
                cols_c.append(n_dom)
            if fmask_a is not None:
                cols_c.append(fmask_a.astype(np.int64))
            cols_c.append(np.floor(uv_src[:, 0] * ub + 1e-4).astype(np.int64))
            cols_c.append(np.floor(uv_src[:, 1] * ub + 1e-4).astype(np.int64))
            if use_nrm_mode >= 2:
                qn_c = (
                    ((nrm[:, 0] > 0).astype(np.int64) << 2)
                    | ((nrm[:, 1] > 0).astype(np.int64) << 1)
                    | (nrm[:, 2] > 0).astype(np.int64)
                )
                cols_c.append(qn_c)
            ks_c = np.stack(cols_c, axis=1)
            dt_c = np.dtype((np.void, ks_c.dtype.itemsize * ks_c.shape[1]))
            kv_c = np.ascontiguousarray(ks_c).view(dt_c).ravel()
            _, fi_c, inv_c = np.unique(kv_c, return_index=True, return_inverse=True)
            # Count ACTUAL surviving post-degenerate vertices so we NEVER waste 18-22% of the VBO budget!
            _nt_c = inv_c[tris]
            _kp_c = (_nt_c[:, 0] != _nt_c[:, 1]) & (_nt_c[:, 1] != _nt_c[:, 2]) & (_nt_c[:, 2] != _nt_c[:, 0])
            _surv_v = int(np.unique(_nt_c[_kp_c]).size) if np.any(_kp_c) else 0
            return _surv_v, fi_c, inv_c, qx_c, qy_c, qz_c

        win_fi = None
        win_inv = None
        win_q = None
        _ub_s1 = 6.0 if _is_compact_part else 6.0
        # Stage 1: Fine sharp-crease tier (<= 6mm cell with octants + crisp UV bins)
        n_s1, fi_s1, inv_s1, qx_s1, qy_s1, qz_s1 = _eval_car_grid(0.006, _ub_s1, 2)
        if n_s1 <= max_verts:
            lo_c, hi_c = 0.0008, 0.006
            win_fi, win_inv, win_q = fi_s1, inv_s1, (qx_s1, qy_s1, qz_s1)
            for _ in range(6):
                mid_c = 0.5 * (lo_c + hi_c)
                nm_c, fim_c, invm_c, qxm, qym, qzm = _eval_car_grid(mid_c, _ub_s1, 2)
                if nm_c <= max_verts:
                    hi_c = mid_c
                    win_fi, win_inv, win_q = fim_c, invm_c, (qxm, qym, qzm)
                else:
                    lo_c = mid_c
        else:
            # Stage 2A..2D: ALWAYS keep 6-hemisphere `n_dom` (use_nrm_mode=1) so opposite-facing shells & 90-deg
            # dash/vent/arch creases NEVER average (+N)+(-N)=0 into crumpled tin-foil shading!
            # Also keep uv_bins >= 4..6 as long as possible so baked-AO UV islands NEVER cross dark gutters!
            _tier_found = False
            for _t_hi, _t_lo, _t_ub in (
                (0.0095, 0.0018, 6.0 if _is_compact_part else 5.0),
                (0.0135, 0.0040, 4.0),
                (0.0200, 0.0070, 3.0),
            ):
                n_st, fi_st, inv_st, qx_st, qy_st, qz_st = _eval_car_grid(_t_hi, _t_ub, 1)
                if n_st <= max_verts:
                    nm_use, ub_use = 1, _t_ub
                    lo_c, hi_c = _t_lo, _t_hi
                    win_fi, win_inv, win_q = fi_st, inv_st, (qx_st, qy_st, qz_st)
                    _tier_found = True
                    break
            if not _tier_found:
                # Extreme fallback: STILL preserve `n_dom` (use_nrm_mode=1) with uv_bins=2!
                nm_use, ub_use = 1, 2.0
                lo_c = 0.0100
                hi_c = 0.0220
                for _ in range(16):
                    nh_c, fih_c, invh_c, qxh, qyh, qzh = _eval_car_grid(hi_c, ub_use, 1)
                    if nh_c <= max_verts:
                        win_fi, win_inv, win_q = fih_c, invh_c, (qxh, qyh, qzh)
                        break
                    lo_c = hi_c
                    hi_c *= 1.32
                if win_fi is None:
                    _, win_fi, win_inv, qxh, qyh, qzh = _eval_car_grid(hi_c, ub_use, 1)
                    win_q = (qxh, qyh, qzh)
            for _ in range(7):
                mid_c = 0.5 * (lo_c + hi_c)
                nm_c, fim_c, invm_c, qxm, qym, qzm = _eval_car_grid(mid_c, ub_use, nm_use)
                if nm_c <= max_verts:
                    hi_c = mid_c
                    win_fi, win_inv, win_q = fim_c, invm_c, (qxm, qym, qzm)
                else:
                    lo_c = mid_c

        # Track which raw triangles had consistent face-vs-vertex normal BEFORE decimation
        # so we ONLY drop triangles that actually folded inside-out during clustering (NEVER dropping raw KN5 meshes!)
        _op0, _op1, _op2 = pos[tris[:, 0]], pos[tris[:, 1]], pos[tris[:, 2]]
        _ofn = np.cross(_op1 - _op0, _op2 - _op0)
        _ofn_len = np.linalg.norm(_ofn, axis=1)
        _ovn = nrm[tris[:, 0]] + nrm[tris[:, 1]] + nrm[tris[:, 2]]
        _orig_dot = np.sum(_ofn * _ovn, axis=1) / np.maximum(
            _ofn_len * np.linalg.norm(_ovn, axis=1), 1e-10
        )
        # Incident triangle-area vertex weights: prevents dense micro-bevel/stitching vertices inside a cell
        # from pulling smooth curved leather bolsters off their true surface!
        _v_area = np.bincount(
            tris.ravel(), weights=np.repeat(_ofn_len.astype(np.float64), 3), minlength=len(pos)
        )
        _v_area = np.maximum(_v_area, 1e-8)

        new_tris = win_inv[tris]
        keep = (
            (new_tris[:, 0] != new_tris[:, 1])
            & (new_tris[:, 1] != new_tris[:, 2])
            & (new_tris[:, 2] != new_tris[:, 0])
        )
        new_tris = new_tris[keep]
        orig_was_pos = _orig_dot[keep] > 0.05
        if len(new_tris) == 0:
            return _ret(pos[win_fi], nrm[win_fi], uv[win_fi], np.zeros(0, dtype=np.uint32), uv1_a[win_fi] if uv1_a is not None else None)
        nc = len(win_fi)
        avg_n = np.zeros((nc, 3), dtype=np.float32)
        for ax in range(3):
            avg_n[:, ax] = np.bincount(win_inv, weights=nrm[:, ax] * _v_area, minlength=nc)
        nlen = np.linalg.norm(avg_n, axis=1, keepdims=True)
        avg_n = np.where(nlen > 1e-6, avg_n / np.maximum(nlen, 1e-6), nrm[win_fi])
        # Cluster-averaged UV inside the tight (qx,qy,qz,gid,n_dom,qu,qv) bin: matches barycenter `avg_p`
        # cleanly without random-index snapping onto adjacent dark baked-AO crevices!
        _c_w = np.maximum(np.bincount(win_inv, weights=_v_area, minlength=nc), 1e-8)
        rep_uv = np.empty((nc, 2), dtype=np.float32)
        rep_uv[:, 0] = (np.bincount(win_inv, weights=uv[:, 0] * _v_area, minlength=nc) / _c_w).astype(np.float32)
        rep_uv[:, 1] = (np.bincount(win_inv, weights=uv[:, 1] * _v_area, minlength=nc) / _c_w).astype(np.float32)
        # True-seam-only 3D position lock (`2.5mm` raw touch + compatible normal `dot > 0.25`):
        # - Adjacent tiles (`gid`), UV bins (`qu/qv`) and 45-deg curvature `n_dom` boundaries that ACTUALLY touch
        #   in raw 3D space (headliner, sun visor, A-pillar, gauge hood seam) lock to the EXACT SAME 3D coordinate
        #   (0.000mm gap -> ZERO sky holes!).
        # - Separate 3D layers 4..15mm apart (outer leather gauge arch / right bolster vs hidden dark plastic sub-dash,
        #   chrome air vent louvers vs recessed black vent duct) NEVER touch -> stay at their true independent 3D
        #   depths (ZERO coplanar Z-fighting & ZERO dark inner-housing triangles poking through curved leather!).
        sp_cols = [win_q[0], win_q[1], win_q[2]]
        if fmask_a is not None:
            sp_cols.append(fmask_a.astype(np.int64))
        sp_keys = np.stack(sp_cols, axis=1)
        sp_dt = np.dtype((np.void, sp_keys.dtype.itemsize * sp_keys.shape[1]))
        sp_kv = np.ascontiguousarray(sp_keys).view(sp_dt).ravel()
        _, _, sp_inv = np.unique(sp_kv, return_index=True, return_inverse=True)

        _t2 = np.rint((pos - bmin) / 0.0025).astype(np.int64)
        _t_ks = np.stack([sp_inv.astype(np.int64), _t2[:, 0], _t2[:, 1], _t2[:, 2]], axis=1)
        _t_dt = np.dtype((np.void, _t_ks.dtype.itemsize * _t_ks.shape[1]))
        _, _t_fi, _t_inv = np.unique(
            np.ascontiguousarray(_t_ks).view(_t_dt).ravel(), return_index=True, return_inverse=True
        )
        _t_rep_c = win_inv[_t_fi]
        _t_ok = np.sum(avg_n[win_inv] * avg_n[_t_rep_c[_t_inv]], axis=1) > 0.25
        _c_grp = np.arange(nc, dtype=np.int64)
        if np.any(_t_ok):
            _v_c = win_inv[_t_ok]
            _v_tv = _t_inv[_t_ok]
            _n_tv = len(_t_fi)
            for _ in range(4):
                _tv_min = np.full(_n_tv, nc, dtype=np.int64)
                np.minimum.at(_tv_min, _v_tv, _c_grp[_v_c])
                np.minimum.at(_c_grp, _v_c, _tv_min[_v_tv])
        _g_u, _g_inv = np.unique(_c_grp, return_inverse=True)
        _n_g = len(_g_u)
        _v_g = _g_inv[win_inv]
        _gw = np.maximum(np.bincount(_v_g, weights=_v_area, minlength=_n_g), 1e-8)[:, None]
        _g_avg_p = np.zeros((_n_g, 3), dtype=np.float64)
        for ax in range(3):
            _g_avg_p[:, ax] = np.bincount(_v_g, weights=pos[:, ax] * _v_area, minlength=_n_g)
        _g_avg_p = (_g_avg_p / _gw).astype(np.float32)
        avg_p = _g_avg_p[_g_inv]
        # Drop zero-area slivers AND triangles that actually folded inside-out during clustering
        tp0, tp1, tp2 = avg_p[new_tris[:, 0]], avg_p[new_tris[:, 1]], avg_p[new_tris[:, 2]]
        tfn = np.cross(tp1 - tp0, tp2 - tp0)
        tfl = np.linalg.norm(tfn, axis=1)
        tvn = avg_n[new_tris[:, 0]] + avg_n[new_tris[:, 1]] + avg_n[new_tris[:, 2]]
        tvl = np.linalg.norm(tvn, axis=1) + 1e-8
        tf_dot = np.sum(tfn * tvn, axis=1) / np.maximum(tfl * tvl, 1e-10)
        ok_tri = (tfl > 1e-10) & ((~orig_was_pos) | (tf_dot > -0.15))
        if np.any(ok_tri):
            new_tris = new_tris[ok_tri]
        rep_uv1 = uv1_a[win_fi] if uv1_a is not None else None
        u2, inv2 = np.unique(new_tris, return_inverse=True)
        return _ret(avg_p[u2], avg_n[u2], rep_uv[u2], inv2.ravel().astype(np.uint32), rep_uv1[u2] if rep_uv1 is not None else None)

    # Always preserve UV quantization WITHOUT modulo folding or clamping!
    # NEVER use np.mod(uv, 1.0) (u=0.0 and u=1.0 would collide to bin 0, collapsing a [0..1] fence
    # panel into a [0..0] horizontal streak!) and NEVER drop qu/qv below uv_bins=2.0 (u=0->0, u=1->2).
    max_attempts = 38 if not allow_area_prune else 30
    cap_relax_step = 0
    for attempt in range(max_attempts):
        hit_cell_cap = max_cell > 0.0 and cell >= max_cell * 0.999
        eff_cell = min(cell, max_cell) if max_cell > 0.0 else cell
        if fmask_a is not None:
            v_cell = np.where(fmask_a, eff_cell, eff_cell * 1.8).astype(np.float32)
            qx = np.rint((pos[:, 0] - bmin[0]) / v_cell).astype(np.int64)
            qy = np.rint((pos[:, 1] - bmin[1]) / v_cell).astype(np.int64)
            qz = np.rint((pos[:, 2] - bmin[2]) / v_cell).astype(np.int64)
        else:
            qx = np.rint((pos[:, 0] - bmin[0]) / eff_cell).astype(np.int64)
            qy = np.rint((pos[:, 1] - bmin[1]) / eff_cell).astype(np.int64)
            qz = np.rint((pos[:, 2] - bmin[2]) / eff_cell).astype(np.int64)
        if watertight_ground:
            # Continuous road/terrain hillsides: weld strictly by 3D spatial grid (NEVER crack along
            # normal-octant or fine UV-bin seams, which tore sky holes into Irohazaka hillsides!).
            keys = np.stack([qx, qy, qz], axis=1)
        elif gid is not None and not allow_area_prune and max_cell == 0.0:
            # Watertight tile-isolated car decimation: ALWAYS keep atlas tile_id (`gid`) AND intra-tile
            # local UV binning (`uv_bins >= 2.0`, NEVER 0.0!) so vertices from opposite sides of high-contrast
            # *_AO.png maps (e.g. Bentley Flying Spur 90-tile atlas!) NEVER weld & scramble UVs across gutters!
            uv_src = uvl_a if uvl_a is not None else uv
            if attempt < 8:
                uv_bins = 8.0
            elif attempt < 14:
                uv_bins = 4.0
            elif attempt < 20:
                uv_bins = 3.0
            else:
                uv_bins = 2.0
            cols_k = [qx, qy, qz, gid]
            if fmask_a is not None:
                cols_k.append(fmask_a.astype(np.int64))
            cols_k.append(np.floor(uv_src[:, 0] * uv_bins + 1e-4).astype(np.int64))
            cols_k.append(np.floor(uv_src[:, 1] * uv_bins + 1e-4).astype(np.int64))
            if attempt < 26:
                qn = (
                    ((nrm[:, 0] > 0).astype(np.int64) << 2)
                    | ((nrm[:, 1] > 0).astype(np.int64) << 1)
                    | (nrm[:, 2] > 0).astype(np.int64)
                )
                cols_k.append(qn)
            keys = np.stack(cols_k, axis=1)
        else:
            if not allow_area_prune:
                # Crisp UV binning preserving every [0..1] panel edge (even at uv_bins=2: u=0 -> 0, u=1 -> 2!).
                # If max_cell cap is reached while still over max_verts, step UV bins down (8->4->2) & drop
                # normal-octant split inside the tight max_cell box so 16-sided bevels/cylinders collapse cleanly
                # without EVER growing eff_cell past max_cell or collapsing u=0 with u=1!
                if hit_cell_cap:
                    uv_bins = 8.0 if cap_relax_step == 0 else (4.0 if cap_relax_step == 1 else 2.0)
                else:
                    uv_bins = 16.0 if attempt < 12 else (8.0 if attempt < 22 else (4.0 if attempt < 30 else 2.0))
            else:
                uv_bins = 32.0 if attempt < 14 else (16.0 if attempt < 22 else 8.0)
            qu = np.floor(uv[:, 0] * uv_bins + 1e-4).astype(np.int64)
            qv = np.floor(uv[:, 1] * uv_bins + 1e-4).astype(np.int64)
            use_qn = (cap_relax_step < 3) if (not allow_area_prune and hit_cell_cap) else (attempt < 24 or hit_cell_cap)
            cols_k2 = [qx, qy, qz]
            if gid is not None:
                cols_k2.append(gid)
            cols_k2.extend([qu, qv])
            if use_qn:
                qn = (
                    ((nrm[:, 0] > 0).astype(np.int64) << 2)
                    | ((nrm[:, 1] > 0).astype(np.int64) << 1)
                    | (nrm[:, 2] > 0).astype(np.int64)
                )
                cols_k2.append(qn)
            keys = np.stack(cols_k2, axis=1)

        # Structured view for fast np.unique across rows
        dt = np.dtype((np.void, keys.dtype.itemsize * keys.shape[1]))
        kv = np.ascontiguousarray(keys).view(dt).ravel()
        _, first_i, inv = np.unique(kv, return_index=True, return_inverse=True)
        done_cap = hit_cell_cap and (allow_area_prune or cap_relax_step >= 3)
        if len(first_i) <= max_verts or attempt == (max_attempts - 1) or done_cap:
            new_tris = inv[tris]
            keep = (
                (new_tris[:, 0] != new_tris[:, 1])
                & (new_tris[:, 1] != new_tris[:, 2])
                & (new_tris[:, 2] != new_tris[:, 0])
            )
            new_tris = new_tris[keep]
            if len(new_tris) == 0:
                if hit_cell_cap and allow_area_prune:
                    return _area_prune_to_budget(pos, nrm, uv, tris, max_verts, uv1_a)
                return _ret(pos[first_i], nrm[first_i], uv[first_i], np.zeros(0, dtype=np.uint32), uv1_a[first_i] if uv1_a is not None else None)
            # Average positions & normals per cluster for smooth curvature
            nc = len(first_i)
            counts = np.bincount(inv, minlength=nc).astype(np.float32)[:, None]
            avg_p = np.zeros((nc, 3), dtype=np.float32)
            avg_n = np.zeros((nc, 3), dtype=np.float32)
            for ax in range(3):
                avg_p[:, ax] = np.bincount(inv, weights=pos[:, ax], minlength=nc)
                avg_n[:, ax] = np.bincount(inv, weights=nrm[:, ax], minlength=nc)
            avg_p /= np.maximum(counts, 1.0)
            nlen = np.linalg.norm(avg_n, axis=1, keepdims=True)
            avg_n = np.where(nlen > 1e-6, avg_n / np.maximum(nlen, 1e-6), nrm[first_i])
            rep_uv = uv[first_i]
            rep_uv1 = uv1_a[first_i] if uv1_a is not None else None
            # Per-triangle 1-to-1 stretch guard: drop ONLY wildly stretched shards (when allow_area_prune=False
            # on solid walls/barriers, allow generous 3.5x + 2.5m margin so continuous walls never tear into sawtooth!)
            if max_stretch_ratio > 0.0 and orig_e is not None and len(new_tris) > 0:
                ne1 = np.linalg.norm(avg_p[new_tris[:, 1]] - avg_p[new_tris[:, 0]], axis=1)
                ne2 = np.linalg.norm(avg_p[new_tris[:, 2]] - avg_p[new_tris[:, 1]], axis=1)
                ne3 = np.linalg.norm(avg_p[new_tris[:, 0]] - avg_p[new_tris[:, 2]], axis=1)
                new_e = np.maximum(np.maximum(ne1, ne2), ne3)
                eff_ratio = max(max_stretch_ratio, 3.5) if not allow_area_prune else max_stretch_ratio
                eff_pad = max(max_stretch_pad, 2.5) if not allow_area_prune else max_stretch_pad
                ok_e = new_e <= (orig_e[keep] * eff_ratio + eff_pad)
                if not np.all(ok_e):
                    new_tris = new_tris[ok_e]
                    if len(new_tris) == 0:
                        return _ret(avg_p[:0], avg_n[:0], rep_uv[:0], np.zeros(0, dtype=np.uint32), rep_uv1[:0] if rep_uv1 is not None else None)
            if not allow_area_prune:
                # Watertight mode: NEVER fall through to _area_prune_to_budget even if max_cell cap hit!
                u2, inv2 = np.unique(new_tris, return_inverse=True)
                return _ret(avg_p[u2], avg_n[u2], rep_uv[u2], inv2.ravel().astype(np.uint32), rep_uv1[u2] if rep_uv1 is not None else None)
            # If max_cell cap was reached and vertex count still exceeds max_verts, prune cleanly by area!
            return _area_prune_to_budget(avg_p, avg_n, rep_uv, new_tris, max_verts, rep_uv1)
        if hit_cell_cap and not allow_area_prune:
            cap_relax_step += 1
        else:
            if gid is not None and not allow_area_prune and max_cell == 0.0:
                cell *= 1.16
            else:
                cell *= 1.22 if not allow_area_prune else 1.18
            if max_cell > 0.0 and cell > max_cell:
                cell = max_cell

    return _ret(pos, nrm, uv, tris.reshape(-1), uv1_a)


# ---------------------------------------------------------------------------
# Material Texture Resolution & Multi-Tile Atlas Packer
# ---------------------------------------------------------------------------

def _material_fallback_rgba(mat: ac_kn5.Kn5Material) -> tuple[int, int, int, int]:
    """Synthesize a plausible swatch color for untextured AC materials."""
    name = (mat.name + " " + mat.shader).lower()
    if "glass" in name or "windscreen" in name or "window" in name:
        return (28, 36, 44, 180)
    if "chrome" in name or "mirror" in name or "metal" in name or "steel" in name or "alum" in name:
        return (195, 200, 208, 255)
    if "carbon" in name:
        return (36, 38, 42, 255)
    if "brake" in name or "red" in name or "tail" in name:
        return (190, 24, 24, 255)
    if "headlight" in name or "white" in name:
        return (235, 238, 242, 255)
    if "amber" in name or "orange" in name or "turn" in name:
        return (230, 140, 24, 255)
    if "tyre" in name or "tire" in name or "rubber" in name:
        return (28, 29, 31, 255)
    if "black" in name or "plastic" in name or "grill" in name or "dark" in name or "int" in name:
        return (34, 36, 40, 255)
    # Try ksDiffuse scalar property (often 0.2..1.0)
    kd = mat.properties.get("ksDiffuse")
    if kd is not None:
        v = int(max(30, min(230, float(kd[0]) * 210.0)))
        return (v, v, v, 255)
    return (168, 174, 184, 255)


def load_skin_overrides(car_dir: pathlib.Path, skin_name: str | None) -> tuple[str, dict[str, bytes]]:
    """Load override texture bytes from AC car's skins/<skin>/ directory."""
    skins_dir = car_dir / "skins"
    if not skins_dir.is_dir():
        return ("default", {})
    chosen: pathlib.Path | None = None
    if skin_name:
        cand = skins_dir / skin_name
        if cand.is_dir():
            chosen = cand
    if chosen is None:
        subdirs = sorted([p for p in skins_dir.iterdir() if p.is_dir()])
        # Prefer first skin that actually contains DDS/PNG livery files; if multiple exist,
        # prefer a non-black showcase skin so car body lines & details read crisply by default.
        valid_skins = [
            sd for sd in subdirs
            if any(f.suffix.lower() in (".dds", ".png", ".jpg", ".tga") for f in sd.iterdir() if f.is_file())
        ]
        if valid_skins:
            non_black = [
                sd for sd in valid_skins
                if not any(tok in sd.name.lower() for tok in ("black", "nero", "noir", "dark", "carbon"))
            ]
            chosen = non_black[0] if non_black else valid_skins[0]
        elif subdirs:
            chosen = subdirs[0]
    if chosen is None:
        return ("default", {})

    overrides: dict[str, bytes] = {}
    for fn in chosen.iterdir():
        if fn.is_file() and fn.suffix.lower() in (".dds", ".png", ".jpg", ".jpeg", ".tga"):
            if fn.name.lower() in ("preview.jpg", "preview.png", "livery.png"):
                continue
            try:
                overrides[fn.name.lower()] = fn.read_bytes()
            except OSError:
                pass
    return (chosen.name, overrides)


def pack_bucket_and_atlas(
    submeshes: list[SubMeshData],
    tex_images: dict[str, Image.Image],
    atlas_size: int = 1024,
    max_verts: int = 24000,
    fallback_rgba: tuple[int, int, int, int] = (140, 145, 155, 255),
    protect_priority_decimation: bool = False,
    reserved_live_dash_key: str | None = None,
    max_cell: float = 0.0,
    max_stretch_ratio: float = 0.0,
    max_stretch_pad: float = 3.0,
    allow_area_prune: bool = True,
    return_uv1: bool = False,
    demoted_keys: set[str] | None = None,
    focus_box: tuple[float, float, float, float] | None = None,
):
    """Merge submeshes into one unified mesh + smart priority-weighted power-of-2 texture atlas.

    Gives priority display/dashboard/gauge/badge textures and textured high-detail surfaces
    generous quadrants (up to 1024px on 2K atlases) while packing flat 1-color swatches into
    compact deduplicated tiles (reclaiming the 75% empty top-left live-dash quadrant and
    supporting >64 keys with zero silent overwrites and true edge-clamp mip gutters).
    """
    if not submeshes:
        empty_ret = (
            np.zeros((0, 3), dtype=np.float32),
            np.zeros((0, 3), dtype=np.float32),
            np.zeros((0, 2), dtype=np.float32),
            np.zeros(0, dtype=np.uint32),
            Image.new("RGBA", (min(256, atlas_size), min(256, atlas_size)), fallback_rgba),
        )
        if return_uv1:
            return (*empty_ret, np.zeros((0, 2), dtype=np.float32))
        return empty_ret

    demoted = demoted_keys or set()

    # Group by tex_key, measure triangle surface area, and detect flat swatches vs detail/display textures
    key_areas: dict[str, float] = {}
    priority_keys: set[str] = set()
    for sm in submeshes:
        tris = sm.indices.reshape(-1, 3)
        p0 = sm.positions[tris[:, 0]]
        p1 = sm.positions[tris[:, 1]]
        p2 = sm.positions[tris[:, 2]]
        area = float(0.5 * np.linalg.norm(np.cross(p1 - p0, p2 - p0), axis=1).sum())
        key_areas[sm.tex_key] = key_areas.get(sm.tex_key, 0.0) + max(area, 1e-4)
        if sm.is_priority_tex and sm.tex_key not in demoted:
            priority_keys.add(sm.tex_key)

    fb_rgb = fallback_rgba[:3]
    flat_keys: set[str] = set()
    flat_rgb_sig: dict[str, tuple[int, int, int]] = {}
    key_weights: dict[str, float] = {}
    for k, area in key_areas.items():
        im = tex_images.get(k)
        is_flat = True
        mean_rgb = fb_rgb
        if im is not None:
            small = np.asarray(im.convert("RGB").resize((32, 32), Image.Resampling.BILINEAR), dtype=np.float32)
            is_flat = float(small.std(axis=(0, 1)).max()) < 3.5
            mr = small.mean(axis=(0, 1))
            mean_rgb = (int(mr[0]) // 4, int(mr[1]) // 4, int(mr[2]) // 4)
        if is_flat and k != reserved_live_dash_key:
            flat_keys.add(k)
            flat_rgb_sig[k] = mean_rgb
            # Flat 1-color swatches (black.dds / chrome.dds / red.dds) never need huge tiles!
            w = min(area, 0.02)
        else:
            if k in priority_keys and "__disp" in k and k not in demoted:
                # Guarantee dashboard clusters & infotainment screens get a razor-sharp 1024x1024 hero quadrant!
                w = max(area * 250.0, 50.0)
            elif k in demoted:
                # Demoted dead cluster replaced by live dash -> minimal weight so infotainment screen wins hero slot!
                w = min(area, 0.05)
            else:
                w = area * (30.0 if k in priority_keys else 1.0)
                if k in priority_keys:
                    w = max(w, 2.5)
        key_weights[k] = w

    ordered_keys = sorted(key_areas.keys(), key=lambda k: key_weights[k], reverse=True)
    has_live_dash = bool(reserved_live_dash_key and reserved_live_dash_key in key_areas and atlas_size >= 512)

    # Deduplicate flat 1-color swatches that share virtually identical RGB (within +/-3 on 0..255)
    uniq_flat_keys: list[str] = []
    flat_alias_to: dict[str, str] = {}
    sig_to_rep: dict[tuple[int, int, int], str] = {}
    for k in ordered_keys:
        if k in flat_keys:
            sig = flat_rgb_sig[k]
            if sig in sig_to_rep:
                flat_alias_to[k] = sig_to_rep[sig]
            else:
                sig_to_rep[sig] = k
                uniq_flat_keys.append(k)

    # Fast path: single unique texture -> use full RGB atlas directly with zero UV distortion!
    if len(ordered_keys) == 1 and not has_live_dash:
        k0 = ordered_keys[0]
        base_img = tex_images.get(k0, Image.new("RGB", (64, 64), fb_rgb))
        atlas = base_img.convert("RGB").resize((atlas_size, atlas_size), Image.Resampling.LANCZOS)
        rects = {k0: (0.0, 0.0, 1.0, 1.0, False)}
    else:
        atlas = Image.new("RGB", (atlas_size, atlas_size), fb_rgb)
        rects: dict[str, tuple[float, float, float, float, bool]] = {}  # (u0, v0, uw, vh, needs_clamp)
        pad = max(4, min(8, atlas_size // 256))

        def place_tile(key: str, x0: int, y0: int, w: int, h: int, fixed_pad: int | None = None) -> None:
            im = tex_images.get(key, Image.new("RGB", (32, 32), fb_rgb)).convert("RGB")
            lpad = fixed_pad if fixed_pad is not None else max(2, min(pad, w // 10, h // 10))
            if w <= 2 * lpad + 2 or h <= 2 * lpad + 2:
                lpad = max(1, min(w // 6, h // 6))
            iw = max(2, w - 2 * lpad)
            ih = max(2, h - 2 * lpad)
            tile = im.resize((iw, ih), Image.Resampling.LANCZOS)
            # True edge-clamp gutter bleed (replicate 1px border outward) so mip levels 0..2 NEVER bleed!
            t_arr = np.asarray(tile, dtype=np.uint8)
            pad_r = max(0, w - iw - lpad)
            pad_b = max(0, h - ih - lpad)
            p_arr = np.pad(t_arr, ((lpad, pad_b), (lpad, pad_r), (0, 0)), mode="edge")
            atlas.paste(Image.fromarray(p_arr, mode="RGB"), (x0, y0))
            rects[key] = (
                (x0 + lpad) / atlas_size,
                (y0 + lpad) / atlas_size,
                iw / atlas_size,
                ih / atlas_size,
                True,
            )

        def pack_keys_into_regions(keys_to_pack: list[str], regions: list[tuple[int, int, int, int]]) -> None:
            """Dynamically pack an arbitrary number of keys (>64 supported!) across rectangular regions
            with zero silent overwrites, allocating counts proportionally to region pixel area."""
            if not keys_to_pack or not regions:
                return
            areas_r = [max(1, rw * rh) for (_, _, rw, rh) in regions]
            tot_a = float(sum(areas_r))
            n_tot = len(keys_to_pack)
            counts = [max(1, int(round(n_tot * (a / tot_a)))) for a in areas_r]
            # Trim or pad counts so sum(counts) == n_tot cleanly
            while sum(counts) > n_tot:
                # decrement largest count > 0
                mi = max(range(len(counts)), key=lambda idx_c: counts[idx_c])
                if counts[mi] > 0:
                    counts[mi] -= 1
                else:
                    break
            while sum(counts) < n_tot:
                mi = max(range(len(counts)), key=lambda idx_c: areas_r[idx_c] / max(counts[idx_c], 1))
                counts[mi] += 1
            ki = 0
            for (rx, ry, rw, rh), cnt in zip(regions, counts):
                if cnt <= 0 or ki >= n_tot:
                    continue
                batch = keys_to_pack[ki : ki + cnt]
                ki += len(batch)
                nb = len(batch)
                cols = max(1, int(math.ceil(math.sqrt(nb * (rw / max(rh, 1))))))
                rows = max(1, int(math.ceil(nb / cols)))
                while cols * rows < nb:
                    cols += 1
                cw = max(4, rw // cols)
                ch = max(4, rh // rows)
                for bi, bkey in enumerate(batch):
                    gx, gy = bi % cols, bi // cols
                    tx = rx + gx * cw
                    ty = ry + gy * ch
                    tw = min(cw, rx + rw - tx)
                    th = min(ch, ry + rh - ty)
                    if tw >= 4 and th >= 4:
                        place_tile(bkey, tx, ty, tw, th)
                    else:
                        # Extreme edge fallback (only if atlas_size is tiny and >1000 keys)
                        place_tile(bkey, rx, ry, min(16, rw), min(16, rh), fixed_pad=1)

        half = atlas_size // 2
        rem_detail = [k for k in ordered_keys if ((not has_live_dash) or k != reserved_live_dash_key) and k not in flat_keys]

        if has_live_dash and reserved_live_dash_key is not None:
            # Reserve exact 32px-aligned top-left (0, 0, dash_w, dash_h) slot (512x256 on 1K/2K atlases)
            # for real-time Switch glCompressedTexSubImage2D dashboard telemetry (mip levels 0..3)!
            dash_w = min(512, half)
            dash_h = min(256, max(128, half // 2))
            place_tile(reserved_live_dash_key, 0, 0, dash_w, dash_h, fixed_pad=4)

            # Reclaim the remaining 75-87.5% of the top-left quadrant instead of wasting 786k px!
            tl_bot = (0, dash_h, dash_w, half - dash_h)
            extra_tl_detail_regs: list[tuple[int, int, int, int]] = []
            if dash_w < half:
                # On 2K atlas (half=1024, dash_w=512): (512,0,512,512) & (512,512,512,512) are full 512px detail slots!
                extra_tl_detail_regs.append((dash_w, 0, half - dash_w, half // 2))
                extra_tl_detail_regs.append((dash_w, half // 2, half - dash_w, half - half // 2))

            # Pack all deduplicated flat swatches into tl_bot (fits 128..384 crisp solid swatches!)
            swatch_used_tl_bot = False
            if uniq_flat_keys and tl_bot[2] >= 32 and tl_bot[3] >= 32:
                pack_keys_into_regions(uniq_flat_keys, [tl_bot])
                swatch_used_tl_bot = True

            # Remaining 3 full hero quadrants stay 100% intact for infotainment screens & primary interior textures!
            free_quads = [(half, 0, half, half), (0, half, half, half), (half, half, half, half)]
            if not swatch_used_tl_bot and tl_bot[2] >= 64 and tl_bot[3] >= 64:
                extra_tl_detail_regs.append(tl_bot)

            if len(rem_detail) <= 3:
                for qi, dk in enumerate(rem_detail):
                    place_tile(dk, *free_quads[qi])
            elif len(rem_detail) <= 3 + len(extra_tl_detail_regs):
                for qi in range(3):
                    place_tile(rem_detail[qi], *free_quads[qi])
                for ei, dk in enumerate(rem_detail[3:]):
                    place_tile(dk, *extra_tl_detail_regs[ei])
            else:
                # Give top 1-2 genuine priority/hero textures full half-atlas quadrants, pack ALL remaining
                # detail textures cleanly across remaining quadrants + reclaimed top-left detail slots!
                n_hero_disp = sum(1 for k in rem_detail[:2] if (k in priority_keys and "__disp" in k))
                if len(rem_detail) <= 16:
                    n_hero = min(2, max(1, n_hero_disp))
                elif len(rem_detail) <= 24:
                    n_hero = 1 if (n_hero_disp >= 1 or key_weights[rem_detail[0]] > 2.0) else 0
                else:
                    # On dense 25..90-texture cabins (e.g. Bentley), ONLY give a 1024px quadrant to a real display screen!
                    n_hero = 1 if (rem_detail[0] in priority_keys and "__disp" in rem_detail[0]) else 0
                for qi in range(n_hero):
                    place_tile(rem_detail[qi], *free_quads[qi])
                rest_det = rem_detail[n_hero:]
                pack_regs = free_quads[n_hero:] + extra_tl_detail_regs
                pack_keys_into_regions(rest_det, pack_regs)
            # If any flat keys weren't packed (unlikely), pack them in the last free region
            unpacked_flat = [k for k in uniq_flat_keys if k not in rects]
            if unpacked_flat:
                pack_keys_into_regions(unpacked_flat, [free_quads[-1]])
        else:
            quads = [(0, 0, half, half), (half, 0, half, half), (0, half, half, half), (half, half, half, half)]
            if not rem_detail:
                # Only flat swatches exist
                pack_keys_into_regions(uniq_flat_keys, [(0, 0, atlas_size, atlas_size)])
            elif 1 <= len(rem_detail) <= 3:
                for qi, dk in enumerate(rem_detail):
                    place_tile(dk, *quads[qi])
                if uniq_flat_keys:
                    pack_keys_into_regions(uniq_flat_keys, quads[len(rem_detail) :])
            else:
                # Reserve a compact corner for all flat swatches when present so detail tiles never fight swatches
                detail_regs: list[tuple[int, int, int, int]] = []
                if uniq_flat_keys:
                    if len(rem_detail) <= 18:
                        n_hero = 2 if (len(priority_keys) >= 1 or len(rem_detail) <= 10) else 1
                    elif len(rem_detail) <= 48:
                        n_hero = 1 if (len(priority_keys) >= 1 or key_weights[rem_detail[0]] / max(sum(key_weights.values()), 1e-6) > 0.25) else 0
                    else:
                        n_hero = 0
                    for qi in range(n_hero):
                        place_tile(rem_detail[qi], *quads[qi])
                    # Use half of the last quadrant for swatches if many detail keys, else compact sub-quadrant
                    sw_h = max(32, min(half // 2, max(64, half // 4 if len(uniq_flat_keys) <= 32 else half // 2)))
                    sw_reg = (half, atlas_size - sw_h, half, sw_h)
                    pack_keys_into_regions(uniq_flat_keys, [sw_reg])
                    detail_regs = list(quads[n_hero:3]) + [(half, half, half, half - sw_h)]
                    pack_keys_into_regions(rem_detail[n_hero:], detail_regs)
                else:
                    if len(rem_detail) <= 24 and (len(priority_keys) >= 1 or key_weights[rem_detail[0]] / max(sum(key_weights.values()), 1e-6) > 0.30):
                        n_hero = 2 if (len(rem_detail) <= 12) else 1
                        for qi in range(n_hero):
                            place_tile(rem_detail[qi], *quads[qi])
                        pack_keys_into_regions(rem_detail[n_hero:], quads[n_hero:])
                    else:
                        pack_keys_into_regions(rem_detail, [(0, 0, atlas_size, atlas_size)])

        # Wire deduplicated flat swatch aliases to their canonical tile rect
        for ak, rep_k in flat_alias_to.items():
            if rep_k in rects:
                rects[ak] = rects[rep_k]

    # Remap UVs & concatenate geometry (deduplicating per-tile vertices to eliminate 3x-5x triangle-soup explosion
    # and carrying exact per-submesh PBR material tags in uv1 without ever merging different material classes!)
    all_pos, all_nrm, all_uv, all_uv_loc, all_uv1, all_idx = [], [], [], [], [], []
    prot_pos, prot_nrm, prot_uv, prot_uv1, prot_idx = [], [], [], [], []
    all_gid: list[np.ndarray] = []
    tex_key_to_tid: dict[str, int] = {}
    v_off = 0
    pv_off = 0
    for sm in submeshes:
        u0, v0, uw, vh, clamped = rects[sm.tex_key]
        p_sm = sm.positions
        n_sm = sm.normals
        uv = sm.uvs.astype(np.float32).copy()
        i_sm = sm.indices.astype(np.uint32)
        uv_loc = None
        if clamped:
            uv = np.nan_to_num(uv, nan=0.0, posinf=0.0, neginf=0.0)
            if sm.tex_key in flat_keys:
                # Flat 1-color swatch: every texel inside the tile is identical -> center UV with ZERO vertex splitting!
                uv[:, 0] = u0 + 0.5 * uw
                uv[:, 1] = v0 + 0.5 * vh
                uv_loc = np.full((len(p_sm), 2), 0.5, dtype=np.float32)
            else:
                u_min, u_max = float(uv[:, 0].min()), float(uv[:, 0].max())
                v_min, v_max = float(uv[:, 1].min()), float(uv[:, 1].max())
                if (u_max - u_min) > 1.05 or (v_max - v_min) > 1.05:
                    tris = i_sm.reshape(-1, 3)
                    # Light longest-UV-edge bisection on oversized tiled triangles (span > 1.02) so repeating
                    # leather/carbon panels fit inside a single tile without border smearing, capped cleanly!
                    p_work, n_work, uv_work = p_sm, n_sm, uv
                    max_bisect_tris = min(len(tris) * 3 + 256, 120000)
                    for _bp in range(3):
                        ua_b = uv_work[tris[:, 0], 0]; ub_b = uv_work[tris[:, 1], 0]; uc_b = uv_work[tris[:, 2], 0]
                        va_b = uv_work[tris[:, 0], 1]; vb_b = uv_work[tris[:, 1], 1]; vc_b = uv_work[tris[:, 2], 1]
                        e0_b = np.maximum(np.abs(ub_b - ua_b), np.abs(vb_b - va_b))
                        e1_b = np.maximum(np.abs(uc_b - ub_b), np.abs(vc_b - vb_b))
                        e2_b = np.maximum(np.abs(ua_b - uc_b), np.abs(va_b - vc_b))
                        big_b = np.maximum(np.maximum(e0_b, e1_b), e2_b) > 1.02
                        nb_b = int(big_b.sum())
                        if nb_b == 0 or (len(tris) + nb_b > max_bisect_tris):
                            break
                        keep_tb = tris[~big_b]
                        sub_tb = tris[big_b]
                        ab, bb, cb = sub_tb[:, 0], sub_tb[:, 1], sub_tb[:, 2]
                        wh_b = np.argmax(np.stack([e0_b[big_b], e1_b[big_b], e2_b[big_b]], axis=1), axis=1)
                        ep0_b = np.where(wh_b == 0, ab, np.where(wh_b == 1, bb, cb))
                        ep1_b = np.where(wh_b == 0, bb, np.where(wh_b == 1, cb, ab))
                        ek_b = (np.minimum(ep0_b, ep1_b).astype(np.uint64) << np.uint64(32)) | np.maximum(ep0_b, ep1_b).astype(np.uint64)
                        _, ef_b, ei_b = np.unique(ek_b, return_index=True, return_inverse=True)
                        up0_b, up1_b = ep0_b[ef_b], ep1_b[ef_b]
                        base_b = len(p_work)
                        p_work = np.vstack([p_work, 0.5 * (p_work[up0_b] + p_work[up1_b])])
                        nn_b = n_work[up0_b] + n_work[up1_b]
                        nl_b = np.linalg.norm(nn_b, axis=1, keepdims=True)
                        nn_b = np.where(nl_b > 1e-6, nn_b / np.maximum(nl_b, 1e-6), np.array([0.0, 1.0, 0.0], dtype=np.float32))
                        n_work = np.vstack([n_work, nn_b])
                        uv_work = np.vstack([uv_work, 0.5 * (uv_work[up0_b] + uv_work[up1_b])])
                        mid_b = (base_b + ei_b).astype(np.uint32)
                        t1_b = np.stack([ab, np.where(wh_b == 0, mid_b, bb), np.where(wh_b == 0, cb, mid_b)], axis=1)
                        t2_b = np.stack([np.where(wh_b == 1, ab, mid_b), np.where(wh_b == 1, mid_b, bb), cb], axis=1)
                        tris = np.vstack([keep_tb, t1_b, t2_b])

                    # Per-triangle tile shift with half-step fallback ONLY for straddling small triangles (span<=0.5),
                    # then deduplicate (orig_v, qbu, qbv) to preserve welded shared vertices (~1.08x vs 5.01x soup!)
                    tu = uv_work[tris, 0]
                    tv = uv_work[tris, 1]
                    tu_min, tu_max = tu.min(axis=1), tu.max(axis=1)
                    tv_min, tv_max = tv.min(axis=1), tv.max(axis=1)
                    bu = np.floor(tu_min)
                    strad_u = (tu_max - bu) > 1.005
                    if np.any(strad_u):
                        can_half_u = strad_u & ((tu_max - tu_min) <= 0.50)
                        bu = np.where(can_half_u, 0.5 * np.floor(tu_min * 2.0), np.where(strad_u, np.floor(tu.mean(axis=1)), bu))
                    bv = np.floor(tv_min)
                    strad_v = (tv_max - bv) > 1.005
                    if np.any(strad_v):
                        can_half_v = strad_v & ((tv_max - tv_min) <= 0.50)
                        bv = np.where(can_half_v, 0.5 * np.floor(tv_min * 2.0), np.where(strad_v, np.floor(tv.mean(axis=1)), bv))

                    qbu = np.rint(bu * 2.0).astype(np.int64)
                    qbv = np.rint(bv * 2.0).astype(np.int64)
                    flat_v = tris.reshape(-1).astype(np.int64)
                    flat_qu = np.repeat(qbu, 3)
                    flat_qv = np.repeat(qbv, 3)
                    dkeys = np.stack([flat_v, flat_qu, flat_qv], axis=1)
                    dt_d = np.dtype((np.void, dkeys.dtype.itemsize * 3))
                    kv_d = np.ascontiguousarray(dkeys).view(dt_d).ravel()
                    _, first_d, inv_d = np.unique(kv_d, return_index=True, return_inverse=True)

                    orig_vd = flat_v[first_d]
                    su_d = (flat_qu[first_d].astype(np.float32)) * 0.5
                    sv_d = (flat_qv[first_d].astype(np.float32)) * 0.5
                    p_sm = p_work[orig_vd]
                    n_sm = n_work[orig_vd]
                    uv_out = uv_work[orig_vd].copy()
                    uv_out[:, 0] = np.clip(uv_out[:, 0] - su_d, 0.002, 0.998)
                    uv_out[:, 1] = np.clip(uv_out[:, 1] - sv_d, 0.002, 0.998)
                    uv = uv_out.astype(np.float32)
                    i_sm = inv_d.astype(np.uint32)
                else:
                    # Wrap by midpoint integer offset so tiny negative/overflow epsilons (e.g. v=[-1.01, -0.03])
                    # shift cleanly by -1 instead of -2 (preventing 100%-clamped black/edge UVs!).
                    u_shift = math.floor(0.5 * (u_min + u_max))
                    v_shift = math.floor(0.5 * (v_min + v_max))
                    uv[:, 0] = np.clip(uv[:, 0] - u_shift, 0.002, 0.998)
                    uv[:, 1] = np.clip(uv[:, 1] - v_shift, 0.002, 0.998)
                uv_loc = uv.copy()
                uv[:, 0] = u0 + uv[:, 0] * uw
                uv[:, 1] = v0 + uv[:, 1] * vh
        if uv_loc is None:
            uv_loc = uv.copy()
        sm_uv1 = np.empty((len(p_sm), 2), dtype=np.float32)
        sm_uv1[:, 0] = np.float32(sm.pbr_uv1[0])
        sm_uv1[:, 1] = np.float32(sm.pbr_uv1[1])
        _sm_low_p = f"{sm.name} {sm.mat_name} {sm.tex_key}".lower()
        _is_fine_detail = any(
            k in _sm_low_p
            for k in (
                "clock", "dial", "vector", "gauge", "cluster", "stalk", "paddle",
                "emblem", "badge", "logo", "button", "anniu", "switch", "vent", "shift",
                "headlin", "sunvisor", "visor", "cantrail",
            )
        )
        _is_ext_seal = any(k in _sm_low_p for k in ("seal_epdm", "weatherstrip", "door_seal", "doors__ext__"))
        _is_live_dash = reserved_live_dash_key is not None and sm.tex_key == reserved_live_dash_key
        is_prot = (
            _is_live_dash
            or (
                protect_priority_decimation
                and (not _is_ext_seal)
                and (sm.is_priority_tex or "__mirg" in sm.tex_key or "__disp" in sm.tex_key or _is_fine_detail)
                and len(p_sm) <= 2500
                and (pv_off + len(p_sm) <= min(7500, max_verts // 6))
            )
        )
        if is_prot:
            # Oversized flat 2D live-dash screens (e.g. Bentley Object2328 = 8,049 verts!) steal ~14% of the
            # entire cockpit VBO budget; gently decimate to <= 900 crisp verts while keeping 100% protected UVs!
            if _is_live_dash and len(p_sm) > 1200 and len(i_sm) >= 3:
                p_sm, n_sm, uv, i_sm, sm_uv1 = cluster_decimate_mesh(
                    p_sm, n_sm, uv.astype(np.float32), i_sm,
                    max_verts=900,
                    allow_area_prune=False,
                    group_ids=np.ones(len(p_sm), dtype=np.int64),
                    uv1=sm_uv1,
                    uv_local=uv_loc.astype(np.float32),
                )
            prot_pos.append(p_sm)
            prot_nrm.append(n_sm)
            prot_uv.append(uv.astype(np.float32))
            prot_uv1.append(sm_uv1)
            prot_idx.append(i_sm + pv_off)
            pv_off += len(p_sm)
        else:
            tid = tex_key_to_tid.setdefault(sm.tex_key, len(tex_key_to_tid))
            # Encode exact PBR class into group_id so vertices from different material classes NEVER weld!
            pbr_code = int(round(sm.pbr_uv1[0] * 10.0)) * 100 + int(round(sm.pbr_uv1[1] * 20.0))
            full_gid = tid * 100000 + pbr_code
            all_pos.append(p_sm)
            all_nrm.append(n_sm)
            all_uv.append(uv.astype(np.float32))
            all_uv_loc.append(uv_loc.astype(np.float32))
            all_uv1.append(sm_uv1)
            all_gid.append(np.full(len(p_sm), full_gid, dtype=np.int64))
            all_idx.append(i_sm + v_off)
            v_off += len(p_sm)

    def _build_fmask(pts_arr: np.ndarray) -> np.ndarray | None:
        if focus_box is None or len(pts_arr) <= max_verts * 2:
            return None
        fx0, fx1, fy_min, fz_max = focus_box
        # Keep the ENTIRE visible upper canopy (windshield header, sunvisors, A-pillars & roof headliner)
        # strictly inside the fine focus zone so high-poly roofs NEVER tear or coarsen above the mirror!
        y_canopy_min = float(np.percentile(pts_arr[:, 1], 88)) - 0.18 if len(pts_arr) >= 64 else 1.05
        fm = (
            (pts_arr[:, 0] >= fx0) & (pts_arr[:, 0] <= fx1)
            & (pts_arr[:, 1] >= fy_min)
            & ((pts_arr[:, 2] <= fz_max) | (pts_arr[:, 1] >= y_canopy_min))
        )
        # Only activate two-tier grid when a meaningful peripheral fraction exists (>= 8%)
        if 0.08 <= float(fm.mean()) <= 0.92:
            return fm
        return None

    if prot_pos and all_pos:
        p_pr = np.vstack(prot_pos)
        n_pr = np.vstack(prot_nrm)
        uv_pr = np.vstack(prot_uv)
        uv1_pr = np.vstack(prot_uv1)
        i_pr = np.concatenate(prot_idx)
        reg_budget = max(6000, max_verts - len(p_pr))
        reg_p_in = np.vstack(all_pos)
        p_rg, n_rg, uv_rg, i_rg, uv1_rg = cluster_decimate_mesh(
            reg_p_in, np.vstack(all_nrm), np.vstack(all_uv), np.concatenate(all_idx),
            max_verts=reg_budget,
            max_stretch_ratio=max_stretch_ratio,
            max_stretch_pad=max_stretch_pad,
            max_cell=max_cell,
            allow_area_prune=allow_area_prune,
            group_ids=np.concatenate(all_gid),
            uv1=np.vstack(all_uv1),
            uv_local=np.vstack(all_uv_loc),
            focus_mask=_build_fmask(reg_p_in),
        )
        pos = np.vstack([p_pr, p_rg])
        nrm = np.vstack([n_pr, n_rg])
        uv = np.vstack([uv_pr, uv_rg])
        uv1_out = np.vstack([uv1_pr, uv1_rg])
        idx = np.concatenate([i_pr, i_rg + len(p_pr)])
    elif prot_pos:
        pos, nrm, uv, uv1_out, idx = (
            np.vstack(prot_pos), np.vstack(prot_nrm), np.vstack(prot_uv), np.vstack(prot_uv1), np.concatenate(prot_idx)
        )
    else:
        pos = np.vstack(all_pos)
        nrm = np.vstack(all_nrm)
        uv = np.vstack(all_uv)
        uv1_in = np.vstack(all_uv1)
        idx = np.concatenate(all_idx)
        pos, nrm, uv, idx, uv1_out = cluster_decimate_mesh(
            pos, nrm, uv, idx,
            max_verts=max_verts,
            max_stretch_ratio=max_stretch_ratio,
            max_stretch_pad=max_stretch_pad,
            max_cell=max_cell,
            allow_area_prune=allow_area_prune,
            group_ids=np.concatenate(all_gid),
            uv1=uv1_in,
            uv_local=np.vstack(all_uv_loc),
            focus_mask=_build_fmask(pos),
        )
    if return_uv1:
        return pos, nrm, uv, idx, atlas, uv1_out
    return pos, nrm, uv, idx, atlas


# ---------------------------------------------------------------------------
# AC Car Mesh Classification & Conversion
# ---------------------------------------------------------------------------

# Precompiled word-boundary regexes for systemic AC mesh classification
# NOTE: NEVER match generic `dash\w*` or `zhongkong\w*` here (that hijacked Dashboard_alcantara / dash_plastic /
# zhongkong leather into emissive display boost & skipped txDetail on 167/242 cars!).
_RE_SCREEN_MON = re.compile(
    r"(?:^|[^a-z])("
    r"mon\d*|monitor|screen\w*|display\w*|lcd\w*|oled\w*|motec\w*|mfd\w*|bosch\w*|cosworth\w*|"
    r"infotainment\w*|gauge\w*|cluster\w*|speedo\w*|tacho\w*|yibiao\w*|"
    r"dash_?screen\w*|dash_?lcd\w*|dash_?disp\w*|dash_?hud\w*|digital_?dash\w*|"
    r"zhongkong_?ping\w*|zhongkong_?screen\w*"
    r")(?:$|[^a-z])"
)
_RE_INT_TOKEN = re.compile(
    r"(?:^|[_\-\s0-9])(int\d*|aoint\d*|intmenkuang\w*|intle\d*|intalight\w*|intlight\w*)(?:$|[_\-\s0-9])"
)
_RE_NON_SCREEN_MAT_KW = (
    "alcantara", "ao_alc", "alcant", "suede", "leather", "pelle", "cuir", "leder", "pige", "zhenpi",
    "wood", "veneer", "walnut", "carpet", "cloth", "fabric", "rubber", "stitch", "strocka", "fengxian",
    "plastic", "piano", "carbon", "chrome", "metal", "alum", "paint", "body", "frame", "bezel",
    "housing", "cover", "trim", "pillar", "vent", "knob", "badge", "logo", "emblem", "symbol",
    "paster_", "headliner", "seat", "door", "console", "glovebox", "mirror",
)
_RE_EXPLICIT_SCREEN_KW = (
    "lcd", "oled", "screen", "monitor", "display", "motec", "mfd", "bosch", "cosworth",
    "infotainment", "navi", "speedo", "tacho", "gauge", "cluster", "yibiao", "phud",
    "hypervision", "skyscreen", "dash_hud", "hud_main", "hud1", "hud_left", "digital_dash",
)


def _is_emissive_material(mat: ac_kn5.Kn5Material) -> bool:
    em = mat.properties.get("ksEmissive")
    if em is None:
        return False
    vals = em[1] if isinstance(em, tuple) and len(em) >= 2 and isinstance(em[1], (list, tuple)) else em
    if isinstance(vals, (list, tuple)):
        return any(isinstance(x, (int, float)) and float(x) > 0.08 for x in vals)
    return isinstance(vals, (int, float)) and float(vals) > 0.08


def _is_true_display_material(name_l: str, mat_l: str, tex_l: str, mat: ac_kn5.Kn5Material) -> bool:
    """True ONLY for genuine self-lit screens, LCD/OLED panels, instrument clusters, gauges, or emissive displays.
    NEVER matches leather/Alcantara/plastic dashboards, center consoles, stitches, or badges."""
    txt = f"{name_l} {mat_l} {tex_l}"
    if any(k in mat_l for k in ("glass", "mirror", "retrovis", "vetro", "cristal")):
        if not any(k in txt for k in ("led", "lcd", "oled", "display", "screen", "gauge", "cluster")):
            return False
    # Reject explicit structural trim materials unless material name itself is an explicit screen
    mat_is_non_screen = any(k in mat_l for k in _RE_NON_SCREEN_MAT_KW)
    mat_is_explicit_scr = any(k in mat_l for k in _RE_EXPLICIT_SCREEN_KW)
    if mat_is_non_screen and not mat_is_explicit_scr:
        # Allow explicitly emissive backlit buttons/switches (`ksEmissive > 0.08`) ONLY if not trim/leather/alcantara
        if _is_emissive_material(mat) and not any(
            k in mat_l for k in ("alcantara", "leather", "wood", "carpet", "cloth", "fabric", "rubber", "stitch", "piano", "carbon", "chrome", "paint", "headliner", "seat", "door", "pillar")
        ):
            return True
        return False
    if _RE_SCREEN_MON.search(txt):
        return True
    if any(k in txt for k in ("navi", "meter", "digital", "chudian", "phud", "hypervision", "skyscreen", "hud_main", "hud1", "dash_hud")):
        return True
    if mat_l.strip() in ("dash", "hud") and not any(k in tex_l for k in ("leather", "alcantara", "carbon", "plastic", "wood")):
        return True
    return _is_emissive_material(mat)


def _is_display_or_priority_material(name_l: str, mat_l: str, tex_l: str, mat: ac_kn5.Kn5Material) -> bool:
    """True for displays/clusters/gauges AND crisp cockpit fine-details (clocks, badges, buttons, stalks)
    that warrant high-priority atlas tiles and decimation protection."""
    if _is_true_display_material(name_l, mat_l, tex_l, mat):
        return True
    txt = f"{name_l} {mat_l} {tex_l}"
    if any(k in txt for k in ("clock", "dial", "anniu", "paster_", "numpad", "num_pad", "badge", "logo", "emblem", "symbol", "button", "switch", "stalk", "paddle")):
        return True
    return False


def _classify_interior_pbr_uv1(
    name_l: str,
    mat_l: str,
    tex_l: str,
    mat: ac_kn5.Kn5Material,
    is_display_mat: bool,
    slot: str = "interior",
) -> tuple[float, float]:
    """Classify an AC interior/steering-wheel material into the locked v_TexCoord1 PBR contract
    shared with native-switch/source/gfx/next_shaders.cpp:
      u1 > 1.75 activates AC PBR path (stock RR3 cars strictly have u1 <= 1.0):
        2.5: matte Alcantara / fabric / suede / carpet / rubber / headliner / seatbelt
        3.5: grain leather / stitched dash / bolsters / steering wheel leather
        4.5: satin plastic (v1 <= 0.5) / carbon fiber weave (v1 > 0.5)
        5.5: gloss piano-black / varnished wood veneer / lacquer clearcoat
        6.5: brushed / anodized aluminum / satin metal / dark chrome / speaker grille
        7.5: polished chrome / bright bezel / silver emblem
        8.5: self-emissive OLED / LCD / gauge / cluster / lit button (v1 ~0.55 UI, ~0.88 LEDs)
    """
    name_l = name_l.lower()
    mat_l = mat_l.lower()
    tex_l = tex_l.lower()
    txt = f"{mat_l} {tex_l}"
    full = f"{name_l} {txt}"

    # 1. Self-emissive screens, LCD/OLED displays, clusters, gauges & lit LEDs
    if is_display_mat:
        em = mat.properties.get("ksEmissive")
        em_val = 0.0
        if em is not None:
            vals = em[1] if isinstance(em, tuple) and len(em) >= 2 and isinstance(em[1], (list, tuple)) else em
            if isinstance(vals, (list, tuple)):
                em_val = max((float(x) for x in vals if isinstance(x, (int, float))), default=0.0)
            elif isinstance(vals, (int, float)):
                em_val = float(vals)
        is_bright_led = em_val >= 0.45 or any(k in full for k in ("led", "shift_light", "rpm_light", "emissive_btn", "lit_btn", "warning"))
        return (8.5, 0.88 if is_bright_led else 0.56)

    # Read AC material specular / Fresnel hints
    ks_spec = float(mat.properties.get("ksSpecular", (0.25,))[0])
    ks_exp = float(mat.properties.get("ksSpecularEXP", (25.0,))[0])
    fres_max = float(mat.properties.get("fresnelMaxLevel", (0.15,))[0])
    sh_l = mat.shader.lower()

    # 2. Carbon fiber trim -> 4.5 with v1 > 0.5 (activates micro-weave in next_shaders.cpp!)
    if any(k in txt for k in ("carbon", "kevlar", "forged_cf", "tanxianwei", "_cf_", "_cf.")) or mat_l.endswith("_cf") or mat_l == "cf":
        return (4.5, 0.82)

    # 3. Gloss piano-black / varnished wood veneer / lacquer -> 5.5
    if any(
        k in txt
        for k in (
            "piano", "gloss_black", "black_gloss", "glossy", "lacquer", "varnish", "clearcoat",
            "wood", "veneer", "walnut", "mahogany", "oak", "ash_wood", "burr", "burl",
            "legno", "holz", "muwen", "black_shiny", "shiny_black", "gloss_trim", "gloss_plastic",
        )
    ):
        return (5.5, 0.74)

    # 4. Matte Alcantara / suede / fabric / cloth / carpet / headliner / rubber / seatbelt -> 2.5
    if any(
        k in txt
        for k in (
            "alcantara", "ao_alc", "alcant", "suede", "fanmaopi", "velvet", "velour",
            "fabric", "cloth", "textile", "carpet", "floor_mat", "floormat", "headliner",
            "ceiling", "roof_liner", "dingpeng", "rubber", "gomma", "seatbelt", "harness",
            "belt", "matt_black", "black_matt", "matte_black", "black_matte", "soft_touch",
            "flat_black", "flock",
        )
    ):
        is_soft = any(k in txt for k in ("alcantara", "suede", "fabric", "cloth", "headliner", "carpet", "velvet", "flock"))
        return (2.5, 0.35 if is_soft else 0.18)

    # 5. Polished chrome / bright bezel vs Brushed / anodized / dark metal -> 7.5 vs 6.5
    # Classify satin/brushed/dark chrome & buttons BEFORE polished chrome (fixes 17.5k Bentley Chrome_Satin
    # & 4.2k Button_Symbol_White getting mirror chrome!)
    if any(k in txt for k in ("button_symbol", "grained", "k29_grained", "textured_black", "textured_plastic")):
        return (4.5, 0.25)

    is_dark_or_brushed_metal = any(
        k in txt
        for k in (
            "brushed", "anodized", "satin_metal", "chrome_satin", "satin_chrome", "brushed_chrome",
            "matte_chrome", "dark_chrome", "black_chrome", "gunmetal", "bronze",
            "alum", "aluminum", "aluminium", "steel", "titan", "alloy", "metal_satin",
            "metal_matte", "metal_dark", "burmester", "naim", "bose", "speaker_grill",
            "paddle", "metal_grey", "grey_metal", "silver_satin", "satin_silver",
        )
    )
    if is_dark_or_brushed_metal:
        return (6.5, 0.45)

    is_polished_chrome = (
        any(k in txt for k in ("chrome", "cromo", "polished", "bright_metal", "silver_trim", "badge_silver", "steer_badge", "mirror_chrome"))
        and not any(k in txt for k in ("black", "dark", "matte", "matt", "satin", "rubber", "plastic", "leather", "button"))
    )
    if is_polished_chrome:
        return (7.5, 0.72)

    if any(k in txt for k in ("metal", "silver", "bezel_silver", "ring_silver", "emblem", "badge", "logo")):
        return (6.5, 0.48)

    # 6. Grain leather / stitched dash / bolsters / steering wheel leather -> 3.5
    if any(
        k in txt
        for k in (
            "leather", "pelle", "cuir", "leder", "pige", "zhenpi", "nappa", "dashle",
            "bolster", "stitch", "strocka", "fengxian", "whitele", "blackle", "redle",
            "brownle", "beigele", "tan_le", "cream_le", "seat", "zuoyi", "armrest",
        )
    ):
        return (3.5, 0.35)

    # 7. Satin plastic / switches / vents / stalks / console / dashboard plastic -> 4.5 (v1 <= 0.5 -> NO weave)
    if any(
        k in txt
        for k in (
            "plastic", "trim", "vent", "stalk", "switch", "button", "knob", "anniu",
            "console", "pillar", "frame", "bezel", "housing", "speaker", "glovebox",
            "dash", "zhongkong", "rollcage", "cage", "tube", "pedal", "shifter",
        )
    ):
        # Honor AC high-gloss clearcoat parameters ONLY on non-grained/non-matte/non-button glossy trim
        if (
            ks_spec >= 0.55 and ks_exp >= 90.0 and fres_max >= 0.35
            and not any(k in txt for k in ("grained", "matte", "matt", "button", "symbol", "switch", "stalk"))
        ):
            return (5.5, 0.65)
        return (4.5, 0.25)

    # 8. Parameter-driven fallback (no keyword match)
    if ("reflection" in sh_l or fres_max >= 0.65) and ks_exp >= 80.0:
        return (6.5, 0.55)
    if ks_spec >= 0.55 and ks_exp >= 90.0:
        return (5.5, 0.62)
    if ks_spec <= 0.14 and ks_exp <= 22.0:
        return (2.5, 0.22)
    if slot == "steering_wheel":
        return (3.5, 0.35)
    return (4.5, 0.28)


def _classify_ac_car_mesh(
    node: ac_kn5.Kn5MeshNode,
    mat: ac_kn5.Kn5Material,
    light_mesh_names: set[str],
    brake_mesh_names: set[str],
    has_cockpit_hr: bool = True,
    generic_name_stems: set[str] | None = None,
) -> str:
    """Classify an AC car KN5 mesh node into an RR3 car slot."""
    path_u = (node.parent_path + "/" + node.name).upper()
    name_l = node.name.lower()
    mat_l = mat.name.lower()
    sh_l = mat.shader.lower()
    tex_l = (mat.diffuse_texture or "").lower()
    # Suppress generic Blender/3DS auto-numbered prefixes (e.g. Temerario's 292 'GrilleAlpha9_Geo_lodA.xxx' nodes)
    # so spurious substrings like 'grill' in node names NEVER override genuine glass/paint/interior materials!
    is_generic_name = bool(generic_name_stems and _node_name_stem(name_l) in generic_name_stems)
    sem_name_l = "" if is_generic_name else name_l
    combo = f"{sem_name_l} {mat_l} {sh_l}"
    combo_tex = f"{combo} {tex_l}"

    # 1. Skip driver, duplicate low-res cockpit (only if COCKPIT_HR exists!), blurred wheels, colliders
    skip_path_toks = ("DRIVER:", "DRIVER_", "COLLIDER", "SHADOW_HELPER", "BLUR_")
    if any(tok in path_u for tok in skip_path_toks):
        return "skip"
    if has_cockpit_hr and "COCKPIT_LR" in path_u:
        return "skip"
    # Guard against skipping suspension wishbones named 'g_Arm_Lower_LF' (contains 'arm_l'!)
    is_susp_arm = any(k in path_u for k in ("SUSP", "WISHBONE", "A_ARM")) or any(
        k in name_l for k in ("arm_lower", "arm_upper", "lower_arm", "upper_arm", "wishbone")
    )
    # Guard against skipping real car parts whose name contains 'driver' (e.g. Ferrari Purosangue
    # DriverDoor / DriverMirror / DriverMirrorCap, BMW M2 windowdriver, S2000 Seat_Driver, Kodiaq KGT_WOOD_DASH_DRIVER!)
    is_driver_car_part = any(
        k in name_l
        for k in (
            "door", "mirror", "window", "glass", "seat", "dash", "panel", "trim", "vent",
            "light", "speaker", "chrome", "plastic", "carbon", "leather", "belt", "harness",
            "handle", "pillar", "visor", "fender", "pedal", "sill", "display", "screen",
            "wood", "side", "body", "floor", "mat", "rear", "front",
        )
    )
    if any(tok in name_l for tok in ("_blur", "blur_", "helmet", "hand_l", "hand_r")):
        return "skip"
    if "driver" in name_l and not is_driver_car_part:
        return "skip"
    if not is_susp_arm and any(tok in name_l for tok in ("arm_l", "arm_r")):
        return "skip"
    if "damage" in name_l or "scratch" in name_l or "dirt" in name_l:
        return "skip"
    # Skip third-party AC mod advertisement / QR-code / WeChat hanging charms (e.g. YU7 GT 'Plane001' 二维码.png)
    if any(
        tok in combo_tex
        for tok in (
            "二维码", "qrcode", "qr_code", "wechat", "微信", "广告",
            "guajian", "xiangpian", "dealer_qr", "ad_card",
            "welcome_light", "puddle_light", "ground_light", "light_cone", "shadow_plane",
        )
    ):
        return "skip"

    # 2. Wheel & Brake Hubs: outermost ancestor dummy MUST decide corner!
    # Prevents cloned child names like WHEEL_RF/wheel_lf.child_SUB005 (bmw_135i_2022_mlz) from leaking
    # all 4 corners into wheel_fl and doubling trackwidth to 3.28m!
    parent_segs = [s.strip() for s in node.parent_path.upper().split("/") if s.strip()]
    first_wheel_corner: str | None = None
    for s in parent_segs:
        if s in ("WHEEL_RF", "WHEEL_LR", "WHEEL_RR", "RIM_RF", "RIM_LR", "RIM_RR", "DISC_RF", "DISC_LR", "DISC_RR"):
            first_wheel_corner = "other"
            break
        if s in ("WHEEL_LF", "RIM_LF", "DISC_LF"):
            first_wheel_corner = "lf"
            break
    if first_wheel_corner == "other":
        return "skip"
    is_under_lf = (first_wheel_corner == "lf") or (
        first_wheel_corner is None and any(s.startswith("WHEEL_LF") for s in parent_segs)
    )
    is_under_other_wheel = (not is_under_lf) and any(
        s.startswith(("WHEEL_RF", "WHEEL_LR", "WHEEL_RR"))
        for s in parent_segs
    )
    if is_under_other_wheel:
        return "skip"
    is_under_other_susp = any(s in ("SUSP_RF", "SUSP_LR", "SUSP_RR", "HUB_RF", "HUB_LR", "HUB_RR") for s in parent_segs)
    if is_under_other_susp and any(k in combo_tex for k in ("caliper", "brake", "pinza", "brembo", "bremobo", "disc", "disk", "rotor", "emblem", "symbol")):
        return "skip"  # RR3 mirrors front-left caliper & rotor automatically
    is_under_lf_susp = any(s in ("SUSP_LF", "HUB_LF") or s.startswith(("SUSP_LF", "HUB_LF")) for s in parent_segs)
    # Guard against center-mounted spare tyres named e.g. 'LOD_A_TYRE_LF_MESH001' outside WHEEL_LF (ks_porsche_908_lh!)
    is_lf_name_match = (not is_under_lf) and any(k in name_l for k in ("wheel_lf", "rim_lf", "tyre_lf", "tire_lf"))
    if is_lf_name_match and len(node.positions) > 0:
        _pw_chk, _ = node.world_geometry()
        if abs(float(_pw_chk[:, 0].mean())) < 0.25:
            is_lf_name_match = False
    if is_under_lf or is_lf_name_match:
        # Check caliper BEFORE rim (e.g. faraday_future_ff91 puts GEO_caliperLF under WHEEL_LF!)
        if any(k in combo_tex for k in ("caliper", "pinza", "brembo", "bremobo", "brake_cal")):
            return "caliper_fl"
        if "brakedisc" in sh_l or any(k in combo for k in ("disc", "disk", "rotor", "brake_d")):
            return "wheel_fl_rotor"
        # Explicit rim node name MUST beat ksTyres shader (fixes Dakar trucks maz_racing & renautl_sherpa_racing!)
        if "rim" in name_l and not any(k in name_l for k in ("tyre", "tire", "rubber")):
            return "wheel_fl_rim"
        if "tyre" in sh_l or any(k in combo for k in ("tyre", "tire", "rubber", "sidewall", "tread")):
            return "wheel_fl_tyre"
        return "wheel_fl_rim"
    if is_under_lf_susp:
        if any(k in combo_tex for k in ("caliper", "pinza", "brembo", "bremobo", "brake_cal")):
            return "caliper_fl"
        if "brakedisc" in sh_l or any(k in combo for k in ("disc", "disk", "rotor", "brake_d", "brake")):
            return "wheel_fl_rotor"

    # 3. Steering Wheel (including common AC typos like 'steet_LR' on hipole_vento_aria_gt3_2023)
    # Exclude suspension steering knuckles/racks/columns/rods, adaptive cornering headlights (steer_light),
    # damage quads (steering_damge), and fixed column shrouds/stalks!
    if (
        "STEER_HR" in path_u
        or "STEER_LR" in path_u
        or "steering_wheel" in name_l
        or "steerwheel" in name_l
        or name_l.startswith("steet_")
        or (
            name_l.startswith("steer")
            and not any(
                ex in name_l
                for ex in (
                    "rack", "susp", "column", "cloumn", "knuckle", "tie_rod", "tierod",
                    "shaft", "joint", "arm", "link", "box", "damper", "hub",
                    "light", "lamp", "damge", "damage", "shroud", "stalk", "lever", "gearstick",
                )
            )
        )
    ):
        # Reject cornering lights / damage quads even if placed inside STEER_HR (e.g. gk_bmw_m235i steer_light, ap_audi_rs7 steering_damge)
        if any(k in combo_tex for k in ("damge", "damage")):
            return "skip"
        if any(k in combo_tex for k in ("steer_light", "light_steer", "glass_light_steer")):
            return "lights"
        if "csp_lights" in combo and not any(k in combo_tex for k in ("led", "rpm", "shift")):
            return "lights"
        if any(k in name_l for k in ("column", "cloumn", "tube_wheel")) and "wheel" not in name_l.replace("tube_wheel", ""):
            return "interior"
        # Skip dynamic AC telemetry digit quads mounted on GT3 steering wheels (e.g. SPEED_0..16, dash_fuel_*)
        if re.match(r"^(speed_\d+|dash_fuel_\d+|dash_abs|dash_tc|dash_lcd_\d+)$", name_l):
            return "skip"
        # Skip transparent glass cover sheets over steering-wheel LCDs (e.g. Ferrari Purosangue glass_screen_stwheel,
        # Cadillac LMDh DISPLAY_GLASS / D_Glass.dds, Toyota GR010 4-vert STEER_GLASS) while keeping shift-LED strips!
        if (
            (
                any(k in combo for k in ("display_glass", "lcd_glass", "screen_glass", "glass_screen", "dash_glass", "gauge_glass", "cluster_glass"))
                or ((node.transparent or mat.blend_mode == 1) and any(k in combo_tex for k in ("ext_glass", "glass_clear", "steer_glass")))
                or ("steer_glass" in combo and len(node.positions) <= 16)
            )
            and not any(k in combo_tex for k in ("led", "shift", "rpm", "light"))
        ):
            return "skip"
        return "steering_wheel"

    # 3b. Skip interior gauge-cluster transparent cover glass, racing cockpit window/safety nets (22 GT3/race cars),
    # low interior windshield banners, F1 headrest pads & AC dynamic digital HUD/LED placeholder quads
    if re.match(r"^(rpm_\d+|led_rpm_\d+|led_kers_\d+|speed_\d+)$", name_l):
        return "skip"
    if (
        any(
            k in combo_tex
            for k in (
                "window_net", "windownet", "int_net", "safety_net", "cockpit_net", "side_net",
                "door_net", "flappy_net", "mesh_net", "driver_net", "rete_finestrino", "side_netz",
                "net_window", "race_net", "gt_net", "net_l", "net_r",
            )
        )
        and not any(k in combo_tex for k in ("bonnet", "magnet", "cabinet", "ethernet", "internet", "cornet", "bayonet"))
    ):
        return "skip"
    if any(k in combo for k in ("display_transparente", "txlaptime", "txdelta", "txfuel", "laptime2", "delta2", "fuel2")):
        return "skip"
    if any(
        k in combo
        for k in (
            "headrest_pads", "headers_pads", "headrest_pad", "geo_int_banner",
            "appuitete", "appui_tete", "appuie_tete", "appuie-tete", "poggiatesta",
        )
    ) or mat_l == "int_banner":
        return "skip"
    if any(k in path_u for k in ("NUEVO CASCO", "HELMET_NEW", "DRIVER:HELMET", "CO_DRIVER")):
        return "skip"
    if (node.transparent or mat.blend_mode == 1) and any(
        k in combo_tex
        for k in (
            "dashboard_glass", "dash_glass", "glass_dash", "gauge_glass", "gauges_glass", "glass_gauge",
            "cluster_glass", "glass_cluster", "speedo_glass", "glass_speedo", "glass_display",
            "display_glass", "int_glass_display",
        )
    ):
        return "skip"
    if ("COCKPIT_HR" in path_u or "INTERIOR" in path_u) and (node.transparent or mat.blend_mode == 1) and "int_glass" in combo:
        return "skip"

    # Detect explicit interior/screen/ambient-interior meshes BEFORE exterior lights & windows!
    is_in_cockpit_path = ("COCKPIT_HR" in path_u or "COCKPIT_LR" in path_u or "INTERIOR" in path_u)
    is_screen_or_gauge = bool(_RE_SCREEN_MON.search(f"{name_l} {mat_l} {tex_l}")) and not any(
        k in combo_tex for k in ("monza", "monster", "demon", "front_bumper", "rear_bumper")
    )
    # Match prefix-glued `*inter_*` (e.g. hk51_p1_spec_nsx_na2 `na2inter_ao_plastic` 13.7k verts!)
    is_glued_inter = (
        ("inter_" in f"{sem_name_l} {mat_l}")
        and not any(k in combo for k in ("intercooler", "intermittent", "internal_glass", "interface", "pointer"))
    )
    is_interior_named = (
        is_in_cockpit_path
        or is_screen_or_gauge
        or is_glued_inter
        or mat_l in ("roor", "pige", "heise_nei")
        or bool(_RE_INT_TOKEN.search(f"{name_l} {mat_l}"))
        or any(
            k in combo_tex
            for k in (
                "interior", "cockpit", "dashboard", "dashle", "dash_plastic", "dash_trim", "seat", "carpet",
                "rollcage", "cage", "console", "pedal", "shifter", "belt", "harness", "alcantara", "ao_alc",
                "alcant", "siege", "siiiiege", "leather", "fabric", "cloth",
                "headliner", "door_in", "pige", "menkuang", "zhongkong", "yibiao", "neishi",
                "zuoyi", "dingpeng", "zhenpi", "chudian", "fengxian", "strocka", "stitch",
                "knopki", "centralcontrol", "postsiege", "changegear", "doorplanner",
                "paster_", "anniu", "numpad", "num_pad", "armrest", "sunvisor", "glovebox",
                "airvent", "ac_vent", "speaker", "ao_speak", "_speak", "heise_nei", "banjin",
                "jiaotiao", "fanmaopi", "whitele", "blackle", "redle", "brownle", "beigele",
                "huawen", "ao_plastic_part", "hud_left", "hud_right", "hud_main", "hud1",
            )
        )
        or (mat_l.strip() == "hud")
    )
    # Guard against exterior paint/tint/print/point/joint/front/turnlight/bumper/horn/WCCARBODY false positives
    if is_interior_named and not is_in_cockpit_path and not is_screen_or_gauge:
        if any(k in combo for k in ("turnlight_int", "brake_int", "headlight", "taillight", "rear_light")):
            is_interior_named = False
        elif any(k in mat_l for k in ("glass", "window", "windscreen", "windshield", "vetro", "cristal")):
            is_interior_named = False
        elif (
            "wccarbody" in mat_l
            or ("external" in tex_l and "internal" not in tex_l)
            or any(
                k in f"{sem_name_l} {mat_l}"
                for k in (
                    "bumper_f", "bumper_r", "front_bumper", "rear_bumper", "carbon_bumper",
                    "skirts_carbon", "side_skirt", "carbon_roof", "ext_roof",
                    "hella_horn", "horn", "cockpit_hood", "rwing", "rear_wing", "spoiler",
                )
            )
        ):
            is_interior_named = False

    # 4. Lights & Colored Lenses / Red Badges BEFORE Windows!
    is_explicit_brake_name = node.name.upper() in brake_mesh_names
    is_clear_outer_light_cover = (
        not is_explicit_brake_name
        and not is_interior_named
        and not any(c in combo_tex for c in ("red", "yellow", "amber", "orange", "brake", "bulb", "shachedeng", "diwei"))
        and (
            any(k in combo for k in (
                "light_cover", "headlight_glass", "headlight_cover",
                "headlamp_glass", "rearlamp_glass", "lamp_glass",
                "lens_clear", "dengzhao",
            ))
            or (
                (mat.blend_mode == 1 or node.transparent)
                and ("window" in mat_l or "glass" in name_l or "glass_clear" in tex_l)
            )
        )
    )
    is_explicit_light_mat = any(
        k in mat_l for k in (
            "light", "lamp", "emis", "glow", "brake", "tail", "head", "led", "indicator", "faro",
            "shachedeng", "weideng", "diwei", "rixingdeng", "zhuanxiangdeng", "dadeng", "chedeng", "dengdai",
        )
    )
    is_mirror_mat_hint = any(
        k in f"{mat_l} {tex_l}" for k in ("mirror", "rearview", "houshi", "retrovisor", "specchio", "jingzi", "espejo")
    )
    is_body_paint_mat = (
        not is_explicit_light_mat
        and not is_mirror_mat_hint
        and (
            "carpaint" in sh_l
            or (
                "damage_dirt" in sh_l
                and not any(k in mat_l for k in ("black", "plastic", "rubber", "glass", "window", "carbon", "grill", "matte", "int_"))
            )
            or any(k in mat_l for k in ("body", "paint", "skin", "livery", "carrozzeria"))
            or any(k in tex_l for k in ("ext_skin", "skin.", "livery", "car_body", "body_d"))
        )
    )
    is_interior_control = is_interior_named or any(
        k in combo for k in ("int_", "display", "buttonbox", "cockpit", "dash", "gauge", "screen", "steer", "light_int")
    )
    in_lights_ini = (
        (node.name.upper() in light_mesh_names or node.name.upper() in brake_mesh_names)
        and not is_body_paint_mat
        and not is_interior_control
        and (len(node.positions) <= 20000 or is_explicit_light_mat)
    )
    if not is_clear_outer_light_cover and not is_interior_control and (
        in_lights_ini
        or any(
            k in combo_tex
            for k in (
                "shachedeng", "weideng", "diweishachedeng", "rixingdeng",
                "zhuanxiangdeng", "dadeng", "chedeng", "dengdai",
            )
        )
        or any(
            k in combo
            for k in (
                "headlight", "taillight", "brakelight", "brake_light", "tail_light", "rear_light",
                "front_light", "light_front", "light_rear", "body-lights", "body_lights",
                "front_main_light", "rear_middle_light", "high_brake", "rear_blub",
                "rear_glass_red", "glass_red", "red_glass", "glass_yellow", "yellow_glass", "glass_amber", "amber_glass", "side_glass_trans",
                "badge_red", "badge_ref", "f_badge_red", "rear_badge_red", "front_badge_ref",
                "lamp", "emissive", "emisive", "led_", "_led", "indicator", "blinker", "turn_signal",
                "turn_light", "faro", "stop_light", "reverse_light", "plate_light",
                "ext_turn", "ext_tail", "r_light_bulb", "lights_ref", "ext_redgls",
            )
        )
    ):
        if not any(k in combo for k in ("light_plastic", "light_frame", "lit_frame", "housing_black", "lightchrome")):
            return "lights"

    # 5a. Interior Rearview Mirror & Side Mirror Glass vs Mirror Housings/Stalks (BEFORE Windows!):
    # Running BEFORE Rule 5 (windows) guarantees nodes named '*_Mirror_glass' (e.g. ks_corvette_c7_cup_p2p
    # GEO_INT_Mirror_glass / EXT_Mirror) route to live reflective 'mirror_glass' instead of transparent glass!
    # - Real reflective mirror glass -> "mirror_glass" (RR3 real-time 3D reflection slot LOD_A_INT_MIRROR_GLASS*).
    # - Never let a generic node name like 'chrome_05' override an explicit mirror material (e.g. Daytona SP3 mat=mirrors!).
    # - Tiny flat mirror-face nodes (<=80 verts, e.g. mercedes_a45s 'mirror middle'/'mirror-L' mat=black) also route to mirror_glass!
    # - Non-painted mirror stalks/housings/bezels route into "interior"; painted outer caps stay in "ext".
    _mir_kw = ("mirror", "rearview", "houshi", "retrovisor", "specchio", "jingzi", "espejo")
    _mir_non_glass_kw = (
        "plastic", "black", "carbon", "chrome", "paint", "body", "rubber",
        "base", "housing", "frame", "trim", "cover", "cap", "shell", "mount", "arm", "stalk",
        "turn", "signal", "led", "indicator", "blinker", "lamp", "light", "bracket", "support", "sill",
    )
    _mir_housing_mat_kw = (
        "misc", "carparts", "detail", "metal", "alum", "interior", "exterior", "chassis", "dash", "door", "ext_",
    )
    _mir_mat_is_explicit_glass = (
        is_mirror_mat_hint
        and not any(k in mat_l for k in _mir_non_glass_kw)
    )
    is_mirror_part = is_mirror_mat_hint or any(k in sem_name_l for k in _mir_kw)
    if is_mirror_part and not is_body_paint_mat:
        has_non_glass_mat = any(k in mat_l for k in _mir_non_glass_kw)
        has_non_glass_name = any(k in sem_name_l for k in _mir_non_glass_kw)
        is_tiny_explicit_mirror_face = (
            any(k in sem_name_l for k in _mir_kw)
            and (not has_non_glass_name)
            and len(node.positions) <= 80
            and not any(k in mat_l for k in ("housing", "frame", "plastic", "cap", "stalk", "paint", "body", "carbon", "base", "cover"))
        )
        is_mirror_glass_node = (
            _mir_mat_is_explicit_glass
            or is_tiny_explicit_mirror_face
            or (
                (not has_non_glass_mat)
                and (not has_non_glass_name)
                and len(node.positions) <= 220
                and not any(k in f"{mat_l} {tex_l}" for k in _mir_housing_mat_kw)
            )
        )
        if is_mirror_glass_node:
            return "mirror_glass"
        if "carpaint" in mat_l or "carpaint" in sh_l:
            return "ext"
        # Route exterior wing/side-mirror housings & mounts to 'misc' (NOT 'interior'), so exterior _a.m3g
        # cab meshes never protrude outside the doors while Cockpit Cam's mirror_stalk_sms still rescues them!
        _is_ext_side_mirror_housing = (not is_in_cockpit_path) and any(
            k in f"{name_l} {mat_l}"
            for k in (
                "wingmirror", "mirrorbase", "mirror_cap", "mirror_mount",
                "mirror_plast", "side_mirror", "mirror_l", "mirror_r",
            )
        )
        if (not _is_ext_side_mirror_housing) and (not is_in_cockpit_path) and len(node.positions) >= 3:
            _pw_mir, _ = node.world_geometry()
            _ax_mir = np.abs(_pw_mir[:, 0])
            if float(_ax_mir.max()) > 0.62 and float(_ax_mir.min()) > 0.42:
                _is_ext_side_mirror_housing = True
        if _is_ext_side_mirror_housing:
            return "misc"
        return "interior"

    # 5b. Transparent Glass / Windscreen ONLY (NEVER blindly steal transparent screens, decals, grilles, plates, or stitching!)
    is_real_tinted_glass = bool(
        node.transparent or mat.blend_mode == 1 or "windscreen" in sh_l or "glass" in sh_l
    )
    # Catch colored/suspension light lenses (e.g. SUSP_LR3 lights_glass yellow.png) before windows!
    if any(k in combo for k in ("lights_glass", "light_glass")) and (
        any(c in combo_tex for c in ("yellow", "amber", "red", "orange")) or name_l.startswith("susp_")
    ):
        return "lights"

    # Skip opaque inner/outer blackglass backing sheets on front windshields (e.g. porsche_919_hybrid_evo_2018
    # glassf_a_SUB8 & glassfint_a_SUB1 mat=blackglass) that otherwise form an opaque wall blocking the cockpit!
    if (not is_real_tinted_glass) and any(k in mat_l for k in ("blackglass", "black_glass")) and (
        name_l.startswith(("glassf_", "glassfint_")) or "windshield" in combo or "windsheild" in combo or "windscreen" in combo
    ):
        return "skip"

    is_non_glass_override = (
        is_screen_or_gauge
        or (not is_real_tinted_glass and any(k in combo_tex for k in ("black_glass", "blackglass")))
        or any(
            k in combo_tex
            for k in (
                "frame", "trim", "seal", "rubber", "wiper",
                "stitch", "strocka", "fengxian", "paster_", "anniu", "decal", "tuzhuang",
                "logo", "badge", "emblem", "plate", "grille", "grill", "grid", "bottom",
                "bumper", "numpad", "num_pad", "vantablack", "heater", "faresi", "ridge",
                "arrow", "mark", "copri", "gaizi", "dengzhu", "bulb", "redpart", "light_int",
                "lightchrome", "chrome",
            )
        )
    )
    has_explicit_glass_identity = (
        "windscreen" in sh_l
        or "glass" in sh_l
        or any(
            k in combo_tex
            for k in (
                "windscreen", "windshield", "windsheild", "glass", "window", "vetro", "cristal",
                "boli", "dengzhao", "chuang", "_gls", "gls_", "ext_gls", "light_gls",
            )
        )
    )
    if has_explicit_glass_identity and not is_non_glass_override:
        return "windows"

    # 6. Cockpit / Interior (full cabin, screens, gauges, doors, roof liner, Pinyin/Russian author names!)
    if is_interior_named:
        return "interior"

    # 7. Exterior Body Paint vs Misc Trim/Carbon/Grilles/Mechanical
    # NOTE: NEVER exclude generic "mesh" (many AC cars name body parts mesh_0..mesh_480, e.g. Lynk & Co 03+ Racing!).
    if (
        "carpaint" in sh_l
        or (
            "damage_dirt" in sh_l
            and not any(k in mat_l for k in ("black", "plastic", "rubber", "glass", "window", "carbon", "grill", "matte", "int_"))
        )
        or any(k in mat_l for k in ("paint", "body", "skin", "livery", "carrozzeria", "hood", "bonnet"))
        or (
            any(k in name_l for k in ("body", "hood", "bonnet", "fender", "bumper", "roof", "trunk", "boot", "door_l", "door_r", "quarter", "skirt"))
            and not any(k in mat_l for k in ("black", "plastic", "rubber", "chrome", "carbon", "grill", "matte", "dark"))
        )
    ):
        is_hood_mat = ("hood" in mat_l or "bonnet" in mat_l) and not any(k in mat_l for k in ("vent", "grill", "latch", "pin", "hinge", "under"))
        if is_hood_mat or not any(k in mat_l for k in ("grill", "grille_mesh", "wire_mesh", "carbon", "plastic", "rubber", "chrome", "exhaust", "muffler", "underbody", "undercarriage", "chassis_bottom", "bottom", "floor", "plate", "license", "badge", "logo", "emblem", "wiper", "black")):
            return "ext"

    if any(k in combo for k in ("carbon", "grill", "grille_mesh", "wire_mesh", "plastic", "rubber", "chrome", "exhaust", "muffler", "pipe", "splitter", "diffuser", "underbody", "bottom", "floor", "chassis", "plate", "license", "badge", "logo", "emblem", "wiper", "vent", "radiator", "engine", "susp", "strut", "spring", "black", "trim", "matte", "screw", "bolt", "hub_lf", "hub_rf", "hub_lr", "hub_rr", "hub_lb", "hub_rb")) or mat_l == "misc":
        return "misc"

    # Default: if shader uses reflection (ksPerPixelReflection / ksPerPixelMultiMap), treat as body paint!
    if "reflection" in sh_l or "multimap" in sh_l:
        return "ext"
    return "misc"


def _calibrate_ac_albedo_for_rr3(img: Image.Image, gamma: float = 0.72, floor_lift: float = 0.0) -> Image.Image:
    """Lift dark AC AO-multiplied sRGB textures so RR3's shaded lighting + gamma pipeline renders true tones.

    Preserves deep blacks (pixels <= 6 stay dark so black backgrounds/gauge faces stay crisp) while
    lifting dark plastic/leather/AO paint midtones cleanly without blowing out highlights.
    """
    arr = np.asarray(img.convert("RGB"), dtype=np.float32) / 255.0
    lifted = np.power(np.clip(arr, 0.0, 1.0), gamma)
    if floor_lift > 0.0:
        # Smooth ramp above black threshold (0.025) so pure black margins don't lift to grey
        gate = np.clip((arr.max(axis=2, keepdims=True) - 0.02) / 0.08, 0.0, 1.0)
        lifted = np.clip(lifted + floor_lift * gate * (1.0 - lifted), 0.0, 1.0)
    return Image.fromarray(np.clip(np.rint(lifted * 255.0), 0, 255).astype(np.uint8), mode="RGB")


def _make_underbody_shadow(size: int = 256) -> Image.Image:
    """Create a clean soft elliptical under-car contact shadow texture (_sha.dxt.dds.z)."""
    im = Image.new("RGB", (size, size), (255, 255, 255))
    draw = ImageDraw.Draw(im)
    # Dark soft ellipse centered inside the car footprint
    m_x = int(size * 0.16)
    m_y = int(size * 0.08)
    draw.ellipse([m_x, m_y, size - m_x, size - m_y], fill=(20, 20, 20))
    im = im.filter(ImageFilter.GaussianBlur(radius=size * 0.075))
    return im


def _make_ac_paint_mask(
    ext_atlas: Image.Image,
    tx_maps_img: Image.Image | None = None,
    size: int = 512,
) -> Image.Image:
    """Synthesize a stock-calibrated per-pixel RR3 exterior _mask texture matching AC paint vs matte carbon/trim.

    Verified directly against stock RR3 car.fsh, stock 2000_nissan_silvias15_mask (R=255, G=0, B=0),
    and Switch next_shaders.cpp kCarClearcoatSnippet:
      - R: specular & clearcoat gloss (255=full showroom automotive clearcoat, ~30=satin-matte carbon/vents)
      - G: vinyl decal suppression (0=real metallic clearcoat paint unlocking colored Fresnel, metallic flake,
           candy lacquer depth & micro-relief shut-lines; ~220=matte plastic/black trim)
      - B: reflection suppression (4=full HDR sky/horizon/ground reflection, 224..236=matte carbon/vents)
    """
    albedo = np.asarray(ext_atlas.convert("RGB").resize((size, size), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
    luma = albedo[:, :, 0] * 0.299 + albedo[:, :, 1] * 0.587 + albedo[:, :, 2] * 0.114
    cmax = albedo.max(axis=2)
    cmin = albedo.min(axis=2)
    sat = (cmax - cmin) / (cmax + 1e-4)

    # Identify dark neutral carbon fiber / rubber / black vents (low luma & low saturation)
    dark_t = np.clip((0.18 - luma) / 0.08, 0.0, 1.0)
    neutral_t = np.clip((0.24 - sat) / 0.12, 0.0, 1.0)
    matte_weight = dark_t * neutral_t  # 1.0 on dark carbon/black vents, 0.0 on painted panels

    # Gloss factor in [0..1] (1.0 = glossy automotive clearcoat paint, 0.06 = satin-matte carbon/plastic)
    gloss = 1.0 - 0.94 * matte_weight

    # When single-texture exterior also supplies AC txMaps (R=spec, G=gloss), let low-gloss matte regions
    # stay matte without dimming glossy painted bodywork below full automotive clearcoat!
    if tx_maps_img is not None:
        tm = np.asarray(tx_maps_img.convert("RGB").resize((size, size), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
        ac_gloss = np.clip(0.5 * (tm[:, :, 0] + tm[:, :, 1]), 0.0, 1.0)
        ac_gloss_norm = np.clip((ac_gloss - 0.12) / 0.42, 0.08, 1.0)
        gloss = np.minimum(gloss, 0.35 * gloss + 0.65 * ac_gloss_norm)

    r_ch = np.clip(np.rint(22.0 + 233.0 * gloss), 18, 255).astype(np.uint8)
    g_ch = np.clip(np.rint((1.0 - gloss) * 220.0), 0, 220).astype(np.uint8)
    b_ch = np.clip(np.rint(236.0 - 232.0 * gloss), 4, 238).astype(np.uint8)
    return Image.fromarray(np.stack([r_ch, g_ch, b_ch], axis=2), mode="RGB")


def _make_misc_with_spec_alpha(misc_atlas: Image.Image) -> Image.Image:
    """Attach a physically accurate SPEC_MASK_IN_ALPHA channel to RR3's _misc texture (DXT5).

    RR3's mm_misc shader evaluates:
        fragColour.rgb += (cubeHighRes * fresnelTerm) * (cubeHighRes.g * diffuseTexture.a);
    Encoding _misc as opaque DXT1 forces alpha=1.0 everywhere, turning black carbon shark fins,
    splitters, diffusers & lower sills into bright mirror chrome! Writing DXT5 with calibrated
    per-pixel alpha keeps carbon/plastic/rubber authentically satin-matte while allowing bright
    metallic/chrome trim & exhausts to gleam cleanly.
    """
    rgb = np.asarray(misc_atlas.convert("RGB"), dtype=np.float32) / 255.0
    luma = rgb[:, :, 0] * 0.299 + rgb[:, :, 1] * 0.587 + rgb[:, :, 2] * 0.114
    cmax = rgb.max(axis=2)
    cmin = rgb.min(axis=2)
    sat = (cmax - cmin) / (cmax + 1e-4)

    # Default matte carbon / black plastic / rubber: very low alpha (~18/255 = 0.07)
    alpha = np.full(luma.shape, 18.0, dtype=np.float32)
    # Colored painted trim / brake calipers / badges: subtle satin sheen (~58/255)
    colored = np.clip((sat - 0.22) / 0.20, 0.0, 1.0) * np.clip((luma - 0.10) / 0.15, 0.0, 1.0)
    alpha = np.maximum(alpha, 18.0 + 44.0 * colored)
    # Bright neutral brushed silver / chrome / exhaust metal: crisp specular (~175/255)
    bright_metal = np.clip((luma - 0.52) / 0.24, 0.0, 1.0) * np.clip((0.20 - sat) / 0.12, 0.0, 1.0)
    alpha = np.maximum(alpha, 18.0 + 157.0 * bright_metal)

    rgba = np.dstack([
        np.clip(np.rint(rgb * 255.0), 0, 255).astype(np.uint8),
        np.clip(np.rint(alpha), 12, 200).astype(np.uint8),
    ])
    return Image.fromarray(rgba, mode="RGBA")


def _make_mirror_glass_tex(width: int = 256, height: int = 128) -> Image.Image:
    """Synthesize a crisp, anti-glare reflective automotive rearview/side mirror glass texture.

    Produces a realistic subtle reflected sky -> horizon glow -> dark asphalt gradient with
    a soft specular sheen so interior & side mirrors always read as solid reflective glass
    instead of hollow transparent cutouts.
    """
    ys = np.linspace(0.0, 1.0, height, dtype=np.float32)[:, None]
    xs = np.linspace(0.0, 1.0, width, dtype=np.float32)[None, :]
    # Sky top (bright cool sky reflection) -> crisp gleaming horizon band at y=0.46 -> slate road reflection bottom
    r = np.where(ys < 0.46, 124.0 + 96.0 * (ys / 0.46), 76.0 + 54.0 * np.exp(-((ys - 0.46) / 0.14) ** 2) - 18.0 * ((ys - 0.46) / 0.54))
    g = np.where(ys < 0.46, 156.0 + 72.0 * (ys / 0.46), 84.0 + 56.0 * np.exp(-((ys - 0.46) / 0.14) ** 2) - 18.0 * ((ys - 0.46) / 0.54))
    b = np.where(ys < 0.46, 192.0 + 48.0 * (ys / 0.46), 96.0 + 58.0 * np.exp(-((ys - 0.46) / 0.14) ** 2) - 16.0 * ((ys - 0.46) / 0.54))
    # Subtle diagonal glass sheen + gentle dark bezel vignette near edges
    sheen = 22.0 * np.exp(-(((xs - 0.35) + (ys - 0.35) * 0.8) / 0.26) ** 2)
    edge_x = np.clip(np.minimum(xs, 1.0 - xs) / 0.07, 0.45, 1.0)
    edge_y = np.clip(np.minimum(ys, 1.0 - ys) / 0.09, 0.45, 1.0)
    vig = edge_x * edge_y
    rgb = np.stack([(r + sheen) * vig, (g + sheen) * vig, (b + sheen) * vig], axis=2)
    return Image.fromarray(np.clip(np.rint(rgb), 40, 242).astype(np.uint8), mode="RGB")


def _make_oem_infotainment_ui(car_name: str, brand: str = "", width: int = 1024, height: int = 512) -> Image.Image:
    """Synthesize a crisp OEM dark-mode automotive infotainment UI for blank CSP Android Auto screens.

    Replaces pure-black placeholder textures (e.g. SU7 Max 1AMo.dds, Wuling rgba000000ff.dds,
    Geely Zhongkong hei) with a clean modern cockpit navigation + telemetry + media display.
    """
    req_w, req_h = int(width), int(height)
    width, height = 1024, 512
    im = Image.new("RGB", (width, height), (11, 15, 23))
    draw = ImageDraw.Draw(im)

    # Subtle radial cockpit glow background via horizontal gradient strips
    arr = np.asarray(im, dtype=np.float32)
    yy = np.linspace(0.0, 1.0, height, dtype=np.float32)[:, None]
    xx = np.linspace(0.0, 1.0, width, dtype=np.float32)[None, :]
    glow = np.exp(-(((xx - 0.28) / 0.42) ** 2 + ((yy - 0.35) / 0.50) ** 2))
    arr[:, :, 0] += 8.0 * glow
    arr[:, :, 1] += 22.0 * glow
    arr[:, :, 2] += 36.0 * glow
    im = Image.fromarray(np.clip(np.rint(arr), 0, 255).astype(np.uint8), mode="RGB")
    draw = ImageDraw.Draw(im)

    # Top status bar
    draw.rectangle([0, 0, width, 44], fill=(16, 22, 33))
    draw.line([0, 44, width, 44], fill=(42, 66, 92), width=2)
    # Clean ASCII display title (brand / model)
    raw_label = f"{brand} {car_name}".strip() if brand and brand.lower() not in car_name.lower() else car_name
    ascii_label = re.sub(r"[^A-Za-z0-9 \-\+\./]", "", raw_label).strip()
    if len(ascii_label) < 2:
        ascii_label = "SMART COCKPIT OS"
    ascii_label = ascii_label[:28].upper()
    draw.text((28, 14), ascii_label, fill=(215, 232, 248))
    draw.text((width - 230, 14), "SPORT+   22C   14:28", fill=(132, 198, 238))

    # Left 56%: Dark-mode circuit navigation map card
    mx0, my0, mx1, my1 = 24, 64, int(width * 0.57), height - 68
    draw.rounded_rectangle([mx0, my0, mx1, my1], radius=18, fill=(17, 25, 38), outline=(44, 74, 104), width=2)
    # Subtle dark map grid roads
    for gx in range(mx0 + 48, mx1 - 20, 68):
        draw.line([gx, my0 + 12, gx, my1 - 12], fill=(24, 35, 52), width=1)
    for gy in range(my0 + 44, my1 - 16, 56):
        draw.line([mx0 + 12, gy, mx1 - 12, gy], fill=(24, 35, 52), width=1)
    # Stylized glowing cyan race-circuit route ribbon
    mw, mh = mx1 - mx0, my1 - my0
    route_pts = [
        (mx0 + int(mw * 0.16), my0 + int(mh * 0.78)),
        (mx0 + int(mw * 0.22), my0 + int(mh * 0.42)),
        (mx0 + int(mw * 0.36), my0 + int(mh * 0.22)),
        (mx0 + int(mw * 0.62), my0 + int(mh * 0.24)),
        (mx0 + int(mw * 0.78), my0 + int(mh * 0.44)),
        (mx0 + int(mw * 0.72), my0 + int(mh * 0.68)),
        (mx0 + int(mw * 0.48), my0 + int(mh * 0.60)),
        (mx0 + int(mw * 0.34), my0 + int(mh * 0.80)),
        (mx0 + int(mw * 0.16), my0 + int(mh * 0.78)),
    ]
    draw.line(route_pts, fill=(28, 96, 138), width=14, joint="curve")
    draw.line(route_pts, fill=(56, 214, 255), width=6, joint="curve")
    # Glowing position marker chevron
    px, py = mx0 + int(mw * 0.36), my0 + int(mh * 0.22)
    draw.ellipse([px - 15, py - 15, px + 15, py + 15], fill=(32, 132, 182))
    draw.polygon([(px, py - 11), (px + 10, py + 9), (px, py + 4), (px - 10, py + 9)], fill=(235, 250, 255))
    # Map top pill
    draw.rounded_rectangle([mx0 + 18, my0 + 16, mx0 + 220, my0 + 52], radius=10, fill=(13, 20, 31), outline=(52, 138, 178), width=1)
    draw.text((mx0 + 32, my0 + 27), "TRACK NAV  |  LIVE", fill=(120, 224, 255))

    # Right 40%: Top Vehicle Drive Mode & Performance Telemetry card
    rx0, rx1 = mx1 + 20, width - 24
    ry0, ry1 = 64, 246
    draw.rounded_rectangle([rx0, ry0, rx1, ry1], radius=18, fill=(19, 27, 41), outline=(50, 76, 108), width=2)
    draw.text((rx0 + 22, ry0 + 18), "DRIVE TELEMETRY", fill=(130, 174, 214))
    draw.rounded_rectangle([rx1 - 116, ry0 + 14, rx1 - 18, ry0 + 40], radius=8, fill=(24, 96, 134))
    draw.text((rx1 - 102, ry0 + 21), "TRACK MODE", fill=(224, 246, 255))
    # Clean horizontal power/grip/aero telemetry bars
    bar_specs = [
        ("POWER", 0.84, (56, 210, 255)),
        ("TRACTION", 0.72, (72, 226, 152)),
        ("BRAKE TEMP", 0.56, (255, 168, 56)),
    ]
    for bi, (lbl, frac, col) in enumerate(bar_specs):
        by = ry0 + 62 + bi * 38
        draw.text((rx0 + 22, by), lbl, fill=(182, 198, 218))
        bx0, bx1 = rx0 + 128, rx1 - 24
        draw.rounded_rectangle([bx0, by + 2, bx1, by + 16], radius=6, fill=(28, 38, 54))
        bw = max(16, int((bx1 - bx0) * frac))
        draw.rounded_rectangle([bx0, by + 2, bx0 + bw, by + 16], radius=6, fill=col)

    # Right bottom card: Media / Climate control
    cy0, cy1 = ry1 + 18, height - 68
    draw.rounded_rectangle([rx0, cy0, rx1, cy1], radius=18, fill=(19, 27, 41), outline=(44, 68, 96), width=2)
    # Album art gradient square
    draw.rounded_rectangle([rx0 + 20, cy0 + 22, rx0 + 114, cy1 - 22], radius=12, fill=(28, 72, 118), outline=(72, 178, 232), width=2)
    draw.ellipse([rx0 + 46, cy0 + 48, rx0 + 88, cy0 + 90], fill=(56, 210, 255))
    draw.text((rx0 + 132, cy0 + 34), "CAR AUDIO  |  HI-RES", fill=(120, 210, 248))
    draw.text((rx0 + 132, cy0 + 62), ascii_label[:20], fill=(226, 236, 246))
    # Progress bar + play icons
    draw.rounded_rectangle([rx0 + 132, cy0 + 96, rx1 - 24, cy0 + 104], radius=4, fill=(32, 44, 64))
    draw.rounded_rectangle([rx0 + 132, cy0 + 96, rx0 + 240, cy0 + 104], radius=4, fill=(64, 216, 255))
    draw.text((rx0 + 132, cy0 + 118), "<<    ||    >>        22.0 C", fill=(168, 192, 216))

    # Bottom touch dock bar
    draw.rectangle([0, height - 52, width, height], fill=(14, 19, 28))
    draw.line([0, height - 52, width, height - 52], fill=(38, 56, 78), width=2)
    dock_labels = ["HOME", "NAV", "MEDIA", "CLIMATE", "TRACK", "APPS"]
    step_x = width // (len(dock_labels) + 1)
    for di, dl in enumerate(dock_labels):
        dx = step_x * (di + 1)
        col = (64, 216, 255) if di in (1, 4) else (154, 172, 194)
        draw.rounded_rectangle([dx - 34, height - 40, dx + 34, height - 12], radius=8, fill=(22, 32, 46), outline=col, width=1)
        draw.text((dx - 20, height - 31), dl, fill=col)

    if (req_w, req_h) != (width, height):
        im = im.resize((max(32, req_w), max(32, req_h)), Image.Resampling.LANCZOS)
    return im


def _make_oem_instrument_cluster_ui(car_name: str, brand: str = "", width: int = 1024, height: int = 384) -> Image.Image:
    """Synthesize a crisp OEM digital driver instrument cluster (RPM bar + speed + gear + track info)."""
    req_w, req_h = int(width), int(height)
    W, H = 1024, 384
    im = Image.new("RGB", (W, H), (10, 14, 22))
    arr = np.asarray(im, dtype=np.float32)
    yy = np.linspace(0.0, 1.0, H, dtype=np.float32)[:, None]
    xx = np.linspace(0.0, 1.0, W, dtype=np.float32)[None, :]
    glow = np.exp(-(((xx - 0.50) / 0.36) ** 2 + ((yy - 0.52) / 0.45) ** 2))
    arr[:, :, 0] += 8.0 * glow
    arr[:, :, 1] += 24.0 * glow
    arr[:, :, 2] += 42.0 * glow
    im = Image.fromarray(np.clip(np.rint(arr), 0, 255).astype(np.uint8), mode="RGB")
    draw = ImageDraw.Draw(im)

    # Outer sleek instrument frame
    draw.rounded_rectangle([14, 14, W - 14, H - 14], radius=24, fill=None, outline=(36, 74, 108), width=3)

    # Top glowing RPM / Power segmented arc bar
    n_seg = 24
    bar_x0, bar_x1 = 68, W - 68
    seg_w = (bar_x1 - bar_x0) // n_seg
    for si in range(n_seg):
        sx0 = bar_x0 + si * seg_w + 3
        sx1 = sx0 + seg_w - 6
        active = si < 17
        if not active:
            col = (26, 36, 50)
        elif si < 12:
            col = (52, 208, 255)
        elif si < 16:
            col = (255, 190, 56)
        else:
            col = (255, 68, 56)
        draw.rounded_rectangle([sx0, 34, sx1, 58], radius=4, fill=col)

    # Left dial ring: Power / Torque / Battery telemetry
    draw.ellipse([70, 88, 290, 308], fill=(15, 22, 34), outline=(44, 120, 168), width=4)
    draw.arc([82, 100, 278, 296], start=135, end=330, fill=(56, 214, 255), width=10)
    draw.text((140, 170), "SPORT+", fill=(96, 226, 255))
    draw.text((146, 200), "86% PWR", fill=(214, 230, 246))
    draw.text((134, 232), "TIRE 2.4 BAR", fill=(120, 168, 204))

    # Center digital speed & gear block
    draw.rounded_rectangle([340, 88, 684, 308], radius=22, fill=(14, 21, 33), outline=(54, 134, 182), width=3)
    draw.text((460, 108), "TRACK MODE", fill=(92, 218, 255))
    draw.text((438, 152), "148   KM/H", fill=(240, 248, 255))
    draw.rounded_rectangle([476, 198, 548, 244], radius=10, fill=(24, 96, 142), outline=(90, 222, 255), width=2)
    draw.text((503, 214), "D4", fill=(240, 252, 255))
    raw_label = f"{brand} {car_name}".strip() if brand and brand.lower() not in car_name.lower() else car_name
    ascii_label = re.sub(r"[^A-Za-z0-9 \-\+\./]", "", raw_label).strip()[:22].upper() or "DIGITAL CLUSTER"
    draw.text((410, 266), ascii_label, fill=(140, 182, 216))

    # Right dial ring: G-force / Lap Delta / Brake temp
    draw.ellipse([734, 88, 954, 308], fill=(15, 22, 34), outline=(44, 120, 168), width=4)
    draw.arc([746, 100, 942, 296], start=210, end=405, fill=(72, 226, 152), width=10)
    draw.text((806, 170), "G-METER", fill=(96, 234, 178))
    draw.text((810, 200), "1.24 G", fill=(224, 240, 250))
    draw.text((796, 232), "ABS / TC ON", fill=(120, 168, 204))

    # Bottom status bar
    draw.line([48, H - 52, W - 48, H - 52], fill=(34, 54, 78), width=2)
    draw.text((74, H - 40), "RANGE 482 KM    |    BRAKE TEMP OK    |    LAP LIVE", fill=(150, 190, 222))

    if (req_w, req_h) != (W, H):
        im = im.resize((max(32, req_w), max(32, req_h)), Image.Resampling.LANCZOS)
    return im


def _compute_dds_mip_hash64(z_dds_bytes: bytes) -> tuple[str, str]:
    """Compute FNV-1a 64-bit hashes of DDS mip 0 and mip 1 matching live_dash_hud.cpp byte-for-byte."""
    if not z_dds_bytes or len(z_dds_bytes) < 16:
        return ("", "")
    try:
        dds = zlib.decompress(z_dds_bytes[4:])
    except Exception:
        return ("", "")
    if len(dds) < 128 + 512 or dds[:4] != b"DDS ":
        return ("", "")
    dds_h, dds_w = struct.unpack_from("<II", dds, 12)
    if dds_w < 64 or dds_h < 64:
        return ("", "")

    def _fnv1a(w: int, h: int, payload: bytes) -> str:
        hv = 14695981039346656037
        mask = 0xFFFFFFFFFFFFFFFF
        for b in struct.pack("<II", w & 0xFFFFFFFF, h & 0xFFFFFFFF):
            hv = ((hv ^ b) * 1099511628211) & mask
        for b in payload[:512]:
            hv = ((hv ^ b) * 1099511628211) & mask
        return f"{hv:016x}"

    mip0_size = max(1, dds_w // 4) * max(1, dds_h // 4) * 8
    mip0_data = dds[128 : 128 + mip0_size]
    h0 = _fnv1a(dds_w, dds_h, mip0_data) if len(mip0_data) >= 512 else ""
    w1, h1_dim = dds_w // 2, dds_h // 2
    mip1_off = 128 + mip0_size
    mip1_size = max(1, w1 // 4) * max(1, h1_dim // 4) * 8
    mip1_data = dds[mip1_off : mip1_off + mip1_size]
    h1 = _fnv1a(w1, h1_dim, mip1_data) if len(mip1_data) >= 512 else ""
    return (h0, h1)


def _render_static_live_dash_preview(
    style: str = "race", max_rpm: int = 8500, is_ev: bool = False, width: int = 512, height: int = 256
) -> Image.Image:
    """Render crisp dark-OLED idle racing telemetry preview matching live_dash_hud.cpp."""
    W, H = 512, 256
    bg = (8, 12, 20) if style == "street" else (10, 12, 16)
    im = Image.new("RGB", (W, H), bg)
    draw = ImageDraw.Draw(im)
    draw.rectangle([4, 4, W - 5, H - 5], outline=(42, 50, 64), width=2)

    # Top 15 shift LEDs (idle dim + 3 green ready LEDs)
    for i in range(15):
        lx = 34 + i * 31
        col = (32, 220, 92) if i < 3 else (26, 30, 36)
        draw.ellipse([lx - 9, 13, lx + 9, 31], fill=col)

    # Segmented RPM bar (idle glow on first 5 segments)
    draw.rectangle([16, 40, W - 16, 68], fill=(18, 22, 30))
    bar_w = W - 36
    for s in range(28):
        sx0 = 18 + (s * bar_w) // 28
        sw = max(2, bar_w // 28 - 3)
        col = ((24, 215, 255) if style == "street" else (36, 232, 96)) if s < 5 else (28, 34, 44)
        draw.rectangle([sx0, 42, sx0 + sw, 66], fill=col)
    draw.rectangle([14, 74, W - 14, 76], fill=(44, 54, 70))

    idle_rpm = 0 if is_ev else int(round(max_rpm * (0.24 if style == "f1" else 0.14)))
    # Crisp 7-seg / block idle digits ('N' + '0')
    if style == "street":
        draw.rectangle([22, 88, 126, 194], fill=(16, 24, 38), outline=(40, 210, 255), width=3)
        draw.text((40, 96), "GEAR", fill=(130, 170, 210))
        # Big 'N'
        draw.rectangle([50, 120, 60, 182], fill=(255, 224, 64))
        draw.rectangle([88, 120, 98, 182], fill=(255, 224, 64))
        draw.line([55, 122, 93, 180], fill=(255, 224, 64), width=9)
        # Big '0' speed
        draw.rectangle([222, 96, 274, 107], fill=(255, 255, 255))
        draw.rectangle([222, 165, 274, 176], fill=(255, 255, 255))
        draw.rectangle([222, 96, 233, 176], fill=(255, 255, 255))
        draw.rectangle([263, 96, 274, 176], fill=(255, 255, 255))
        draw.text((232, 184), "KM/H", fill=(80, 215, 255))
        draw.rectangle([370, 88, 492, 194], fill=(16, 22, 34), outline=(48, 62, 84), width=2)
        draw.text((384, 100), f"RPM {idle_rpm}", fill=(255, 235, 110))
        draw.text((384, 134), "THR ----", fill=(64, 230, 110))
        draw.text((384, 164), "BRK ----", fill=(255, 84, 84))
    else:
        draw.rectangle([200, 84, 312, 200], fill=(20, 24, 32), outline=(255, 208, 36), width=4)
        # Big 'N' in gear box
        draw.rectangle([226, 100, 239, 184], fill=(255, 235, 64))
        draw.rectangle([273, 100, 286, 184], fill=(255, 235, 64))
        draw.line([232, 102, 280, 182], fill=(255, 235, 64), width=11)
        # Left '0 KM/H'
        draw.text((24, 88), "KM/H", fill=(120, 210, 255))
        draw.rectangle([136, 108, 182, 118], fill=(255, 255, 255))
        draw.rectangle([136, 174, 182, 184], fill=(255, 255, 255))
        draw.rectangle([136, 108, 146, 184], fill=(255, 255, 255))
        draw.rectangle([172, 108, 182, 184], fill=(255, 255, 255))
        # Right RPM
        draw.text((328, 90), "RPM", fill=(180, 192, 210))
        draw.text((328, 112), f"{idle_rpm}", fill=(64, 240, 130))
        draw.text((328, 148), "THR", fill=(64, 230, 110))
        draw.rectangle([374, 148, 492, 162], fill=(24, 30, 38))
        draw.text((328, 174), "BRK", fill=(255, 86, 86))
        draw.rectangle([374, 174, 492, 188], fill=(24, 30, 38))

    draw.rectangle([14, 208, W - 14, 210], fill=(44, 54, 70))
    draw.text((22, 222), "L1 0:00.0", fill=(210, 224, 240))
    draw.text((366, 222), "OIL 92  TYR 85", fill=(135, 185, 225))
    if (width, height) != (W, H):
        im = im.resize((width, height), Image.Resampling.LANCZOS)
    return im


def _detect_and_bind_live_dash_lcd(
    cockpit_sms: list[SubMeshData],
    sw_centered: list[SubMeshData],
    mat_images: dict[str, Image.Image],
    sw_pivot: np.ndarray,
    s_sw_cockpit: float,
    is_open_cockpit: bool,
    display_name: str,
    car_dir_name: str,
    physics_meta: dict[str, Any],
) -> dict[str, Any] | None:
    """Detect the car's primary driver instrument cluster / steering-wheel LCD, canonicalize its
    front face UVs to upright [0..1]x[0..1], bind it to dedicated '__live_dash_lcd' slot, and return
    dash_hud.json metadata (without hash yet; hashes are filled after DXT1 encoding)."""
    _EXCL_TOKS = (
        "glass", "mirror", "retrovis", "vetro", "cristal", "porta_", "boundary",
        "bezel", "frame", "housing", "cover", "carbon", "plastic", "chrome", "metal",
        "paint", "trim", "knob", "button", "led_0", "led_1", "rpmled", "rpm_0",
        "rpm_1", "tag_", "nav", "radio", "media", "climate", "ac_panel", "zhongkong",
        "arrow", "needle", "lancetta", "headup", "windshield_hud", "steer_part", "clock",
        "black_matt", "matt_black", "black_matte", "matte_black", "_matt", "_matte",
        "black_gloss", "gloss_black", "no render",
    )
    _EXPLICIT_LCD_OVERRIDE = (
        "g_lcd", "sw_lcd", "dash_lcd", "digital_dash", "maincluster", "motec",
        "hud_main", "dash_hud", "lcd.dds", "lcd.png", "cluster_lcd", "hud1",
    )
    _TIER_A = (
        "lcd", "display", "maincluster", "strumento", "motec", "bosch", "cosworth",
        "mfd", "digital_dash", "dash_lcd", "race_screen", "cockpit_disp", "cluster",
        "phud", "hypervision", "skyscreen", "hud_main", "hud1", "hud_left", "dash_hud",
    )
    _TIER_B = ("dashboard", "yibiao", "speedo", "tacho", "gauge", "screen", "dash", "hud")
    _EXACT_DISP_NAMES = ("d2", "d1", "dash2", "mon_drv", "drv_disp")
    _NON_DISP_TEX = ("carbon", "leather", "alcantara", "plastic", "wood", "carpet", "chrome", "metal", "black0")

    def _score_list(sms: list[SubMeshData], target: str) -> list[tuple[float, int, SubMeshData, np.ndarray]]:
        out: list[tuple[float, int, SubMeshData, np.ndarray]] = []
        # Detect classic analog-needle clusters (e.g. Honda NSX NA2 ARROW_SPEED/ARROW_RPM) so alpha-tested
        # tiny indicator-decal strips never get hijacked into a sliver live-dash LCD!
        _has_analog_needles = any(
            any(tk in s.name.lower() for tk in ("arrow_speed", "arrow_rpm", "needle_speed", "needle_rpm", "lancetta"))
            for s in cockpit_sms
        )
        for idx, sm in enumerate(sms):
            if len(sm.positions) < 3 or len(sm.indices) < 3:
                continue
            sm_l = sm.name.strip().lower()
            mat_l_s = sm.mat_name.strip().lower()
            tex_l_s = sm.tex_key.lower()
            name_mat = f"{sm_l} {mat_l_s}"
            comb = f"{name_mat} {tex_l_s}"
            if _has_analog_needles and (sm.is_alpha or "decal" in sm_l) and not any(t in comb for t in _EXPLICIT_LCD_OVERRIDE):
                continue
            is_explicit_lcd = any(t in comb for t in _EXPLICIT_LCD_OVERRIDE)
            # Check structural exclusions ONLY against node+mat name (NEVER let shared sw_buttons.dds kill sw_LCD!),
            # and never let a sloppy Blender material like '12 - Car Paint' kill an explicit g_LCD/LCD.dds screen!
            if is_explicit_lcd:
                if any(t in name_mat for t in ("glass", "mirror", "bezel", "frame", "housing", "cover", "arrow", "needle", "led_0", "led_1")):
                    continue
            else:
                if any(t in name_mat for t in _EXCL_TOKS):
                    continue
                if any(t in tex_l_s for t in _NON_DISP_TEX):
                    continue
            hit_a = is_explicit_lcd or any(t in comb for t in _TIER_A) or (sm_l in _EXACT_DISP_NAMES) or (mat_l_s in _EXACT_DISP_NAMES)
            hit_b = any(t in comb for t in _TIER_B)
            if not (hit_a or hit_b):
                continue
            if target == "sw":
                pw = sm.positions / np.float32(max(s_sw_cockpit, 1e-4)) + sw_pivot.astype(np.float32)
            else:
                pw = sm.positions
            dx = float(pw[:, 0].max() - pw[:, 0].min())
            dy = float(pw[:, 1].max() - pw[:, 1].min())
            dz = float(pw[:, 2].max() - pw[:, 2].min())
            ctr = pw.mean(axis=0)
            is_panoramic_phud = any(t in comb for t in ("phud", "hypervision", "skyscreen")) or sm_l in _EXACT_DISP_NAMES
            max_dx = 0.72 if is_panoramic_phud else 0.56
            if dx < 0.045 or dy < 0.025 or dx > max_dx or dy > 0.28:
                continue
            if abs(float(ctr[0]) - float(sw_pivot[0])) > (0.28 if is_panoramic_phud else 0.24):
                continue
            if float(ctr[1]) < float(sw_pivot[1]) - 0.18 or float(ctr[1]) > float(sw_pivot[1]) + 0.34:
                continue
            if float(ctr[2]) > float(sw_pivot[2]) + 0.14:
                continue

            # Skip vintage analog-only round dial sheets unless explicitly digital/cluster or dark/blank
            orig_im = mat_images.get(sm.tex_key)
            is_stub_or_dark = True
            if orig_im is not None and min(orig_im.size) >= 64:
                probe = np.asarray(orig_im.convert("RGB").resize((32, 32), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
                is_stub_or_dark = float(probe.mean()) < 0.22 or float(probe.std()) < 0.10
            if (not hit_a) and (not is_stub_or_dark) and any(k in comb for k in ("gauges", "tacho", "speedo", "dashes_d")):
                # Vintage classic analog cluster with bright printed dials (e.g. Ferrari 308/312T) — keep authentic!
                continue

            sc = 0.0
            if target == "sw" and hit_a:
                sc += 260.0
            elif hit_a:
                sc += 165.0
            elif target == "sw":
                sc += 150.0
            else:
                sc += 95.0
            aspect = dx / max(dy, 1e-4)
            if aspect >= 1.25:
                sc += 42.0
            elif 0.85 <= aspect <= 1.18 and ("rpm" in comb or "dial" in comb):
                sc -= 65.0
            sc -= abs(float(ctr[0]) - float(sw_pivot[0])) * 260.0
            if dz > 0.14:
                sc -= 35.0
            if is_stub_or_dark:
                sc += 25.0
            if (not sm.is_alpha) and float(ctr[1]) <= float(sw_pivot[1]) + 0.22 and (mat_l_s == "dash" or "dashboard" in comb):
                sc += 45.0
            if (not is_explicit_lcd) and (mat_l_s == "hud" or (sm.is_alpha and "hud" in comb)):
                sc -= 85.0
            out.append((sc, idx, sm, pw))
        return out

    cands_sw = [(s, "sw", i, sm, pw) for s, i, sm, pw in _score_list(sw_centered, "sw")]
    cands_int = [(s, "int", i, sm, pw) for s, i, sm, pw in _score_list(cockpit_sms, "int")]
    all_cands = sorted(cands_sw + cands_int, key=lambda x: -x[0])
    if not all_cands:
        return None

    best_sc, target, sm_idx, sm_orig, pw_orig = all_cands[0]
    tris_all = sm_orig.indices.reshape(-1, 3)

    # Group triangles by vertex-sharing connected components so multi-part LCD meshes (e.g. Ferrari F2004
    # g_LCD having main upper LCD + disconnected bottom rotary dial strips) isolate ONLY the primary wide
    # upper screen WITHOUT ever splitting a 4-vertex quad or curved panel diagonally in half!
    n_v_orig = len(pw_orig)
    uf_parent = list(range(n_v_orig))

    def _uf_find(a: int) -> int:
        while uf_parent[a] != a:
            uf_parent[a] = uf_parent[uf_parent[a]]
            a = uf_parent[a]
        return a

    for t_a, t_b, t_c in tris_all.tolist():
        ra, rb, rc = _uf_find(t_a), _uf_find(t_b), _uf_find(t_c)
        if ra != rb:
            uf_parent[rb] = ra
        if ra != rc:
            uf_parent[rc] = ra

    comp_tris: dict[int, list[int]] = {}
    for ti, (t_a, _tb, _tc) in enumerate(tris_all.tolist()):
        comp_tris.setdefault(_uf_find(t_a), []).append(ti)

    tri_band_mask = np.ones(len(tris_all), dtype=bool)
    if len(comp_tris) > 1:
        # Check if components separate vertically into distinct Y bands (e.g. main LCD vs tiny bottom strips)
        comp_infos: list[tuple[float, float, float, float, float, list[int]]] = []
        for _root, tlist in comp_tris.items():
            c_verts = np.unique(tris_all[tlist])
            cx0, cx1 = float(pw_orig[c_verts, 0].min()), float(pw_orig[c_verts, 0].max())
            cy0, cy1 = float(pw_orig[c_verts, 1].min()), float(pw_orig[c_verts, 1].max())
            cdx, cdy = cx1 - cx0, cy1 - cy0
            if cdx >= 0.040 and cdy >= 0.020:
                comp_infos.append((cdx * cdy, cy0, cy1, cx0, cx1, tlist))
        if comp_infos:
            # Keep primary screen component + any sibling screen components within the same vertical screen band
            comp_infos.sort(key=lambda x: -(x[0] * (1.35 if 0.5 * (x[1] + x[2]) >= float(pw_orig[:, 1].mean()) else 1.0)))
            best_area, by0, by1, _bx0, _bx1, _bt = comp_infos[0]
            bh = max(by1 - by0, 0.02)
            sel_tris: list[int] = []
            for area_c, cy0, cy1, _cx0, _cx1, tlist in comp_infos:
                # Include sibling halves of a split/curved display sharing the same Y band (e.g. Porsche 992 dual panels!)
                ov_y = min(by1, cy1) - max(by0, cy0)
                if ov_y >= -0.012 and (ov_y / max(min(bh, cy1 - cy0), 1e-4)) >= 0.35:
                    sel_tris.extend(tlist)
            if sel_tris and len(sel_tris) < len(tris_all):
                tri_band_mask = np.zeros(len(tris_all), dtype=bool)
                tri_band_mask[sel_tris] = True

    # Separate front screen face from rear housing ONLY on genuine closed 3D boxes (meshes having BOTH
    # driver-facing fn_z > +0.25 AND backward-facing fn_z < -0.25 walls separated in Z).
    # NEVER Z-chop single-layer tilted screens (e.g. Lamborghini Temerario MAINCLUSTER tilted 6.4cm in Z)!
    p0_t, p1_t, p2_t = pw_orig[tris_all[:, 0]], pw_orig[tris_all[:, 1]], pw_orig[tris_all[:, 2]]
    fn = np.cross(p1_t - p0_t, p2_t - p0_t)
    fn_len = np.linalg.norm(fn, axis=1) + 1e-8
    fn_z = fn[:, 2] / fn_len
    tri_zc = (p0_t[:, 2] + p1_t[:, 2] + p2_t[:, 2]) * (1.0 / 3.0)
    band_fnz = fn_z[tri_band_mask]
    band_zc = tri_zc[tri_band_mask]
    z_band_span = float(band_zc.max() - band_zc.min()) if len(band_zc) > 0 else 0.0
    pos_fn = band_fnz > 0.25
    neg_fn = band_fnz < -0.25
    is_closed_3d_box = (
        z_band_span > 0.028
        and int(pos_fn.sum()) >= 2
        and int(neg_fn.sum()) >= 2
        and abs(float(band_zc[pos_fn].mean()) - float(band_zc[neg_fn].mean())) > 0.015
    )
    if is_closed_3d_box:
        z_cut = float(band_zc.max()) - z_band_span * 0.45
        front_mask = tri_band_mask & (np.abs(fn_z) > 0.20) & (tri_zc >= z_cut)
    else:
        # Single-layer planar or curved/tilted screen: keep ALL screen triangles intact (drop only thin 90-deg side lips)
        front_mask = tri_band_mask & (np.abs(fn_z) > 0.12)
    # On ultra-wide panoramic windshield-base PHUD strips (e.g. Xiaomi YU7 GT 'monc' spanning 0.90m),
    # isolate the driver-side instrument zone centered over the steering wheel so telemetry digits
    # render crisp & undistorted while the passenger half retains its original static PHUD artwork.
    orig_dx = float(pw_orig[:, 0].max() - pw_orig[:, 0].min())
    if orig_dx > 0.58 and target == "int":
        tri_xc = (p0_t[:, 0] + p1_t[:, 0] + p2_t[:, 0]) * (1.0 / 3.0)
        drv_mask = front_mask & (np.abs(tri_xc - float(sw_pivot[0])) <= 0.24)
        if int(drv_mask.sum()) >= 4:
            front_mask = drv_mask
    if int(front_mask.sum()) < 2:
        front_mask = tri_band_mask

    front_tris = tris_all[front_mask].copy()
    back_tris = tris_all[~front_mask]
    # Enforce driver-facing CCW winding (fn_z > 0) on every front screen triangle so ZERO triangles cull!
    ft_fn = np.cross(pw_orig[front_tris[:, 1]] - pw_orig[front_tris[:, 0]], pw_orig[front_tris[:, 2]] - pw_orig[front_tris[:, 0]])
    flip_w = ft_fn[:, 2] < 0.0
    if np.any(flip_w):
        front_tris[flip_w, 1], front_tris[flip_w, 2] = front_tris[flip_w, 2].copy(), front_tris[flip_w, 1].copy()

    u_f, inv_f = np.unique(front_tris, return_inverse=True)
    f_pos = sm_orig.positions[u_f].copy()
    f_pw = pw_orig[u_f].copy()
    f_nrm = sm_orig.normals[u_f].copy()
    # Ensure front screen normals face driver (+Z) for clean interior lighting
    neg_nz = f_nrm[:, 2] < 0.0
    if np.any(neg_nz):
        f_nrm[neg_nz] *= -1.0
    f_uv_raw = sm_orig.uvs[u_f].astype(np.float32).copy()
    f_idx = inv_f.ravel().astype(np.uint32)

    # Systemically suppress coplanar/overlapping static startup splash quads, opaque protective screen glass,
    # duplicate LOD screen quads, and static AC 2D animated gauge sub-quads sitting directly on/in front of
    # the live display (e.g. Temerario Object017 'Lamborghini' splash + WHITEGAUGES/GREENFADE/RPMNEEDLE,
    # GR010 STEER_GLASS, F2004 g_Steer_Glass cover), and apply a clean +1.8mm driver-facing bias!
    fx0, fx1 = float(f_pw[:, 0].min()), float(f_pw[:, 0].max())
    fy0, fy1 = float(f_pw[:, 1].min()), float(f_pw[:, 1].max())
    fz0, fz1 = float(f_pw[:, 2].min()), float(f_pw[:, 2].max())
    f_area_xy = max((fx1 - fx0) * (fy1 - fy0), 1e-5)
    target_list = sw_centered if target == "sw" else cockpit_sms
    suppress_indices: set[int] = set()
    _GAUGE_SUB_TOKS = (
        "startscreen", "object017", "steer_glass", "displays_glass", "diplays_glass",
        "lcd_glass", "dash_glass", "screen_glass", "cluster_glass", "glass_clear",
        "whitegauges", "greenfade", "bluefade", "rpmneedle", "regenandbattery",
        "oiltemp", "oilpressure", "watertemp", "battery_", "fdsfds",
    )
    for oi, osm in enumerate(target_list):
        if oi == sm_idx or len(osm.positions) < 3:
            continue
        opw = (osm.positions / np.float32(max(s_sw_cockpit, 1e-4)) + sw_pivot.astype(np.float32)) if target == "sw" else osm.positions
        ox0, ox1 = float(opw[:, 0].min()), float(opw[:, 0].max())
        oy0, oy1 = float(opw[:, 1].min()), float(opw[:, 1].max())
        oz0, oz1 = float(opw[:, 2].min()), float(opw[:, 2].max())
        if oz1 < fz0 - 0.012 or oz0 > fz1 + 0.032:
            continue
        ix = max(0.0, min(fx1, ox1) - max(fx0, ox0))
        iy = max(0.0, min(fy1, oy1) - max(fy0, oy0))
        ov_frac = (ix * iy) / f_area_xy
        ocomb = f"{osm.name} {osm.mat_name} {osm.tex_key}".lower()
        # Case A: Same-size duplicate screen / startup splash / opaque screen cover glass
        if ov_frac >= 0.45 and (ox1 - ox0) <= (fx1 - fx0) * 1.55 and (oy1 - oy0) <= (fy1 - fy0) * 1.55:
            suppress_indices.add(oi)
            continue
        # Case B: Small AC digital-instrument sub-quads (temp bars, battery icons, fake needles) sitting strictly
        # inside the live LCD rectangle (never touching steering wheel rim/housing or physical tach pods!)
        strictly_inside = (
            ox0 >= fx0 - 0.018 and ox1 <= fx1 + 0.018
            and oy0 >= fy0 - 0.018 and oy1 <= fy1 + 0.018
        )
        if strictly_inside and len(osm.positions) <= 80 and (
            any(tk in ocomb for tk in _GAUGE_SUB_TOKS) or (ov_frac >= 0.03 and (oz1 - oz0) <= (fz1 - fz0) + 0.012)
        ):
            # Protect actual physical center tach rings/dials on dual-panel clusters (e.g. Porsche 992 gaugecluster_rpm)
            if not any(k in ocomb for k in ("central_rpm", "gaugecluster_rpm", "tach_ring", "bezel", "housing")):
                suppress_indices.add(oi)
                continue
        # Case C: Transparent/opaque steering wheel glass cover (e.g. F2004 g_Steer_Glass) covering the LCD
        if any(tk in ocomb for tk in ("steer_glass", "lcd_glass", "dash_glass", "cluster_glass")) and ov_frac >= 0.45:
            suppress_indices.add(oi)

    z_push_world = 0.0018  # +1.8mm toward driver (+Z) cleanly clears coplanar backplate
    z_push_local = z_push_world * (s_sw_cockpit if target == "sw" else 1.0)
    f_pos[:, 2] += np.float32(z_push_local)
    f_pw[:, 2] += np.float32(z_push_world)

    # Canonicalize display UVs into guaranteed upright [0..1]x[0..1] (+X_right -> +u, +Y_up -> -v, orient=0)!
    orig_im = mat_images.get(sm_orig.tex_key)
    is_tiny_stub = orig_im is None or min(orig_im.size) <= 16
    u_span = float(f_uv_raw[:, 0].max() - f_uv_raw[:, 0].min())
    v_span = float(f_uv_raw[:, 1].max() - f_uv_raw[:, 1].min())
    use_planar = is_tiny_stub or u_span > 1.05 or v_span > 1.05 or u_span < 0.05 or v_span < 0.05

    if not use_planar:
        # Compute 3D->UV Jacobian on front triangles to verify clean monotonic screen mapping
        ft = f_idx.reshape(-1, 3)
        fp0, fp1, fp2 = f_pw[ft[:, 0]], f_pw[ft[:, 1]], f_pw[ft[:, 2]]
        fuv0, fuv1, fuv2 = f_uv_raw[ft[:, 0]], f_uv_raw[ft[:, 1]], f_uv_raw[ft[:, 2]]
        e1, e2 = fp1 - fp0, fp2 - fp0
        det = e1[:, 0] * e2[:, 1] - e1[:, 1] * e2[:, 0]
        vld = np.abs(det) > 1e-7
        if np.any(vld):
            w = np.abs(det[vld])
            du1, dv1 = fuv1[vld, 0] - fuv0[vld, 0], fuv1[vld, 1] - fuv0[vld, 1]
            du2, dv2 = fuv2[vld, 0] - fuv0[vld, 0], fuv2[vld, 1] - fuv0[vld, 1]
            inv_d = 1.0 / det[vld]
            du_dx = float(np.sum(w * (du1 * e2[vld, 1] - du2 * e1[vld, 1]) * inv_d) / np.sum(w))
            du_dy = float(np.sum(w * (-du1 * e2[vld, 0] + du2 * e1[vld, 0]) * inv_d) / np.sum(w))
            dv_dx = float(np.sum(w * (dv1 * e2[vld, 1] - dv2 * e1[vld, 1]) * inv_d) / np.sum(w))
            dv_dy = float(np.sum(w * (-dv1 * e2[vld, 0] + dv2 * e1[vld, 0]) * inv_d) / np.sum(w))
            j_det = abs(du_dx * dv_dy - du_dy * dv_dx)
            if j_det < 1.5:
                use_planar = True
        else:
            use_planar = True

    if use_planar:
        # Clean planar driver-facing screen-space projection (solves 1x1 CSP Lua stubs & wrapped clusters!)
        xmin, xmax = float(f_pw[:, 0].min()), float(f_pw[:, 0].max())
        ymin, ymax = float(f_pw[:, 1].min()), float(f_pw[:, 1].max())
        u_can = (f_pw[:, 0] - xmin) / max(xmax - xmin, 1e-4)
        v_can = (ymax - f_pw[:, 1]) / max(ymax - ymin, 1e-4)
        f_uv_can = np.stack([np.clip(u_can, 0.0, 1.0), np.clip(v_can, 0.0, 1.0)], axis=1).astype(np.float32)
    else:
        u_can = (f_uv_raw[:, 0] - float(f_uv_raw[:, 0].min())) / max(u_span, 1e-4)
        v_can = (f_uv_raw[:, 1] - float(f_uv_raw[:, 1].min())) / max(v_span, 1e-4)
        if abs(dv_dx) > abs(du_dx) and abs(du_dy) > abs(dv_dy):
            # UV is rotated 90 degrees relative to 3D screen axes -> swap U & V!
            u_can, v_can = v_can, u_can
            du_dx, dv_dy = dv_dx, du_dy
        if du_dx < 0.0:
            u_can = 1.0 - u_can
        if dv_dy > 0.0:
            v_can = 1.0 - v_can
        f_uv_can = np.stack([np.clip(u_can, 0.0, 1.0), np.clip(v_can, 0.0, 1.0)], axis=1).astype(np.float32)

    # Determine visual OLED dashboard theme (f1 / race / street / wide) + authoritative EV & gear count
    car_tag = f"{display_name} {car_dir_name}".lower()
    gears = int(physics_meta.get("gears", 6))
    max_rpm = int(physics_meta.get("max_rpm", 8500))
    top_spd = float(physics_meta.get("top_speed_kmh", 300.0))
    is_ev = bool(physics_meta.get("is_ev", False))
    gear_fracs = list(physics_meta.get("gear_fracs", []))
    phys_aspect = float(f_pw[:, 0].max() - f_pw[:, 0].min()) / max(float(f_pw[:, 1].max() - f_pw[:, 1].min()), 1e-4)
    if is_open_cockpit:
        style = "f1"
    elif target == "int" and phys_aspect >= 2.55 and float(f_pw[:, 0].max() - f_pw[:, 0].min()) >= 0.32:
        # Ultra-wide dual-panel cluster flanking a central physical tachometer pod (e.g. Porsche 992 GT3 R!)
        style = "wide"
    elif target == "sw" or any(
        k in car_tag for k in ("gt3", "gt4", "gte", "gt2", "lmh", "lmdh", "lmu", "lmp", "tcr", "cup", "race", "challenger_gt", "f50gt", "gt1", "dtm", "f1", "formula", "proto")
    ):
        style = "race"
    else:
        style = "street"

    live_key = "__live_dash_lcd"
    mat_images[live_key] = _render_static_live_dash_preview(style=style, max_rpm=max_rpm, is_ev=is_ev)

    live_sm = SubMeshData(
        f_pos, f_nrm, f_uv_can, f_idx, live_key, sm_orig.name,
        is_priority_tex=True, mat_name=sm_orig.mat_name, pbr_uv1=(8.5, 0.62),
    )
    if len(back_tris) > 0:
        u_b, inv_b = np.unique(back_tris, return_inverse=True)
        # Demote replaced cluster housing/backplate from hero display priority so real infotainment screens
        # (e.g. SU7 Ultra center 1440x900 HyperOS tablet) receive the full 1024x1024 hero quadrant!
        back_sm = SubMeshData(
            sm_orig.positions[u_b], sm_orig.normals[u_b], sm_orig.uvs[u_b],
            inv_b.ravel().astype(np.uint32), sm_orig.tex_key, sm_orig.name + "_back",
            is_priority_tex=False, mat_name=sm_orig.mat_name, pbr_uv1=(4.5, 0.25),
        )
        target_list[sm_idx] = back_sm
    else:
        target_list[sm_idx] = live_sm
    # Delete suppressed overlapping startup logos, opaque cover glass & static gauge sub-quads in reverse index order
    if suppress_indices:
        for del_i in sorted(suppress_indices, reverse=True):
            if del_i != sm_idx and 0 <= del_i < len(target_list):
                del target_list[del_i]
    if len(back_tris) > 0:
        target_list.insert(0, live_sm)

    return {
        "version": 1,
        "target": target,
        "mesh_name": sm_orig.name,
        "rect": [0, 0, 512, 256],
        "orient": 0,
        "style": style,
        "max_rpm": max_rpm,
        "top_speed_kmh": round(top_spd, 1),
        "gears": max(1, min(9, gears)),
        "is_ev": 1 if is_ev else 0,
        "gear_fracs": gear_fracs,
        "_replaced_tex_key": sm_orig.tex_key,
    }


def _find_dark_boxes_in_screen(
    luma: np.ndarray,
    thresh: float,
    min_w_frac: float,
    max_w_frac: float,
    min_h_frac: float,
    max_h_frac: float,
    min_fill: float = 0.78,
    margin_frac: float = 0.01,
    require_bright_ring_delta: float = 0.0,
) -> list[tuple[int, int, int, int]]:
    """Detect rectangular unpopulated CSP Lua widget holes inside an already-lit infotainment screen."""
    H, W = luma.shape
    if H < 64 or W < 64:
        return []
    # Downsample to <=180px wide for instant connected-component analysis
    dw = min(180, W)
    dh = max(32, int(round(H * dw / W)))
    sx = W / dw
    sy = H / dh
    small = np.asarray(
        Image.fromarray(np.clip(luma, 0, 255).astype(np.uint8), mode="L").resize((dw, dh), Image.Resampling.BILINEAR),
        dtype=np.float32,
    )
    mask = small < thresh
    mx = max(1, int(round(dw * margin_frac)))
    my = max(1, int(round(dh * margin_frac)))
    if margin_frac > 0.0:
        mask[:my, :] = False
        mask[dh - my :, :] = False
        mask[:, :mx] = False
        mask[:, dw - mx :] = False

    visited = np.zeros_like(mask, dtype=bool)
    boxes: list[tuple[int, int, int, int]] = []
    for y in range(dh):
        for x in range(dw):
            if not mask[y, x] or visited[y, x]:
                continue
            stack = [(y, x)]
            visited[y, x] = True
            min_x = max_x = x
            min_y = max_y = y
            cnt = 0
            while stack:
                cy, cx = stack.pop()
                cnt += 1
                if cx < min_x: min_x = cx
                if cx > max_x: max_x = cx
                if cy < min_y: min_y = cy
                if cy > max_y: max_y = cy
                for ny, nx in ((cy - 1, cx), (cy + 1, cx), (cy, cx - 1), (cy, cx + 1)):
                    if 0 <= ny < dh and 0 <= nx < dw and mask[ny, nx] and not visited[ny, nx]:
                        visited[ny, nx] = True
                        stack.append((ny, nx))
            bw = max_x - min_x + 1
            bh = max_y - min_y + 1
            wf = bw / dw
            hf = bh / dh
            if not (min_w_frac <= wf <= max_w_frac and min_h_frac <= hf <= max_h_frac):
                continue
            if cnt / max(1, bw * bh) < min_fill:
                continue
            x0 = max(0, int(round(min_x * sx)))
            y0 = max(0, int(round(min_y * sy)))
            x1 = min(W, int(round((max_x + 1) * sx)))
            y1 = min(H, int(round((max_y + 1) * sy)))
            if x1 - x0 < 32 or y1 - y0 < 32:
                continue
            if require_bright_ring_delta > 0.0:
                pad_r = max(6, int(round(min(W, H) * 0.015)))
                rx0, ry0 = max(0, x0 - pad_r), max(0, y0 - pad_r)
                rx1, ry1 = min(W, x1 + pad_r), min(H, y1 + pad_r)
                box_mean = float(luma[y0:y1, x0:x1].mean())
                ring_vals = []
                if ry0 < y0: ring_vals.append(luma[ry0:y0, x0:x1].ravel())
                if y1 < ry1: ring_vals.append(luma[y1:ry1, x0:x1].ravel())
                if rx0 < x0: ring_vals.append(luma[y0:y1, rx0:x0].ravel())
                if x1 < rx1: ring_vals.append(luma[y0:y1, x1:rx1].ravel())
                if not ring_vals:
                    continue
                ring_mean = float(np.concatenate(ring_vals).mean())
                if ring_mean < box_mean + require_bright_ring_delta:
                    continue
            boxes.append((x0, y0, x1, y1))
    return boxes


def _repair_partial_black_screen_holes(img: Image.Image, car_name: str, brand: str = "") -> Image.Image:
    """Fill unpopulated pure-black CSP Lua widget holes inside lit infotainment screens (e.g. SU7 Ultra).

    Preserves 100% of surrounding OEM HyperOS/car UI (status bar, dock, media controls, logos) and
    NEVER modifies dark-background RPM/gauge clusters (which have overall mean < 40).
    """
    rgb_im = img.convert("RGB")
    arr = np.asarray(rgb_im, dtype=np.float32)
    luma = 0.299 * arr[:, :, 0] + 0.587 * arr[:, :, 1] + 0.114 * arr[:, :, 2]
    # Guard: only operate on lit infotainment UIs (never dark-background gauge dials!)
    if float(luma.mean()) < 40.0 or float((luma > 60.0).mean()) < 0.30:
        return rgb_im

    repaired = rgb_im.copy()
    draw = ImageDraw.Draw(repaired)
    H, W = luma.shape
    patched_boxes: list[tuple[int, int, int, int]] = []

    # Pass A: Large pure-black CSP Lua navigation / telemetry widget cutouts (luma < 20)
    black_holes = _find_dark_boxes_in_screen(
        luma, thresh=20.0,
        min_w_frac=0.14, max_w_frac=0.68,
        min_h_frac=0.28, max_h_frac=0.92,
        min_fill=0.78, margin_frac=0.0,
    )
    for (x0, y0, x1, y1) in black_holes:
        bw, bh = x1 - x0, y1 - y0
        r = max(10, min(28, min(bw, bh) // 16))
        # Dark slate-navy HyperOS navigation card matching surrounding bright blue UI
        draw.rounded_rectangle([x0 + 2, y0 + 2, x1 - 2, y1 - 2], radius=r, fill=(18, 28, 44), outline=(56, 118, 168), width=max(2, W // 480))
        # Map road grid lines
        step_x = max(24, bw // 6)
        step_y = max(24, bh // 9)
        for gx in range(x0 + step_x, x1 - 10, step_x):
            draw.line([gx, y0 + 14, gx, y1 - 14], fill=(27, 42, 64), width=1)
        for gy in range(y0 + step_y, y1 - 14, step_y):
            draw.line([x0 + 14, gy, x1 - 14, gy], fill=(27, 42, 64), width=1)
        # Glowing cyan race circuit loop inside the card
        pts = [
            (x0 + int(bw * 0.24), y0 + int(bh * 0.72)),
            (x0 + int(bw * 0.20), y0 + int(bh * 0.44)),
            (x0 + int(bw * 0.36), y0 + int(bh * 0.26)),
            (x0 + int(bw * 0.68), y0 + int(bh * 0.24)),
            (x0 + int(bw * 0.80), y0 + int(bh * 0.42)),
            (x0 + int(bw * 0.66), y0 + int(bh * 0.58)),
            (x0 + int(bw * 0.46), y0 + int(bh * 0.54)),
            (x0 + int(bw * 0.38), y0 + int(bh * 0.74)),
            (x0 + int(bw * 0.24), y0 + int(bh * 0.72)),
        ]
        draw.line(pts, fill=(28, 108, 162), width=max(8, bw // 30), joint="curve")
        draw.line(pts, fill=(72, 220, 255), width=max(4, bw // 65), joint="curve")
        px, py = x0 + int(bw * 0.36), y0 + int(bh * 0.26)
        mr = max(8, bw // 28)
        draw.ellipse([px - mr, py - mr, px + mr, py + mr], fill=(42, 152, 212))
        draw.polygon([(px, py - mr + 2), (px + mr - 3, py + mr - 3), (px, py + 2), (px - mr + 3, py + mr - 3)], fill=(238, 252, 255))
        # Top navigation pill
        draw.rounded_rectangle([x0 + 16, y0 + 18, x1 - 16, y0 + max(56, bh // 11)], radius=12, fill=(13, 22, 36), outline=(62, 158, 214), width=2)
        draw.text((x0 + 30, y0 + 28), "TRACK NAV   |   LIVE", fill=(140, 228, 255))
        # Bottom telemetry bar inside nav card
        ty0 = y1 - max(88, bh // 6)
        draw.rounded_rectangle([x0 + 16, ty0, x1 - 16, y1 - 16], radius=12, fill=(14, 23, 38), outline=(46, 92, 134), width=2)
        draw.text((x0 + 30, ty0 + 14), "SPORT+   |   TRACK TELEMETRY", fill=(170, 212, 242))
        bx0, bx1 = x0 + 30, x1 - 30
        by = ty0 + max(42, (y1 - 16 - ty0) // 2)
        draw.rounded_rectangle([bx0, by, bx1, by + 12], radius=6, fill=(28, 42, 62))
        draw.rounded_rectangle([bx0, by, bx0 + int((bx1 - bx0) * 0.78), by + 12], radius=6, fill=(68, 222, 255))
        patched_boxes.append((x0, y0, x1, y1))

    # Pass B: Dark unpopulated CSP Lua album-art / widget squares surrounded by bright UI cards
    album_holes = _find_dark_boxes_in_screen(
        luma, thresh=45.0,
        min_w_frac=0.10, max_w_frac=0.36,
        min_h_frac=0.14, max_h_frac=0.48,
        min_fill=0.80, margin_frac=0.05,
        require_bright_ring_delta=35.0,
    )
    for (x0, y0, x1, y1) in album_holes:
        # Skip if overlapping a Pass A patched box
        if any(not (x1 <= px0 or x0 >= px1 or y1 <= py0 or y0 >= py1) for px0, py0, px1, py1 in patched_boxes):
            continue
        bw, bh = x1 - x0, y1 - y0
        # Render sleek gradient Hi-Res album art cover cleanly into the square
        yy_a = np.linspace(0.0, 1.0, bh, dtype=np.float32)[:, None]
        xx_a = np.linspace(0.0, 1.0, bw, dtype=np.float32)[None, :]
        dist = np.sqrt((xx_a - 0.5) ** 2 + (yy_a - 0.5) ** 2)
        ar = np.clip(28.0 + 46.0 * (1.0 - yy_a) + 90.0 * np.exp(-((dist - 0.24) / 0.14) ** 2), 18, 240)
        ag = np.clip(74.0 + 78.0 * (1.0 - xx_a) + 110.0 * np.exp(-((dist - 0.24) / 0.14) ** 2), 36, 248)
        ab = np.clip(142.0 + 82.0 * yy_a + 80.0 * np.exp(-(dist / 0.36) ** 2), 80, 255)
        art = Image.fromarray(np.stack([ar, ag, ab], axis=2).astype(np.uint8), mode="RGB")
        ad = ImageDraw.Draw(art)
        cx, cy = bw // 2, bh // 2
        cr = max(14, min(bw, bh) // 3)
        ad.ellipse([cx - cr, cy - cr, cx + cr, cy + cr], outline=(218, 246, 255), width=max(2, bw // 55))
        ir = max(6, cr // 3)
        ad.ellipse([cx - ir, cy - ir, cx + ir, cy + ir], fill=(235, 250, 255))
        ad.rounded_rectangle([1, 1, bw - 2, bh - 2], radius=max(8, min(bw, bh) // 14), outline=(120, 206, 248), width=max(2, bw // 75))
        repaired.paste(art, (x0, y0))

    return repaired


def _compose_blank_screen_for_uv_panels(
    sms: list[SubMeshData],
    sw_pivot: np.ndarray,
    car_name: str,
    brand: str = "",
    size: int = 1024,
) -> Image.Image:
    """Compose a multi-panel OEM display texture fitted 1:1 into each screen's exact UV sub-rectangle.

    Fixes cars whose single blank screen texture (e.g. SU7 Max 1AMo.dds, Trumpchi Empow Dash_Mon.dds)
    packs BOTH the driver instrument cluster and center infotainment display into separate UV regions:
    each panel gets its own uncropped, properly oriented display drawn directly into its UV rect!
    """
    canvas = Image.new("RGB", (size, size), (10, 14, 22))
    # Collect per-triangle 3D centroids and wrapped UVs matching pack_bucket_and_atlas exactly!
    tri_x, tri_y, tri_u, tri_v = [], [], [], []
    tri_vx, tri_vy, tri_vu, tri_vv = [], [], [], []
    for sm in sms:
        if len(sm.indices) < 3 or len(sm.positions) < 3:
            continue
        uv = np.nan_to_num(sm.uvs.astype(np.float32), nan=0.0, posinf=0.0, neginf=0.0).copy()
        u_min, u_max = float(uv[:, 0].min()), float(uv[:, 0].max())
        v_min, v_max = float(uv[:, 1].min()), float(uv[:, 1].max())
        if (u_max - u_min) <= 1.05 and (v_max - v_min) <= 1.05:
            uv[:, 0] = np.clip(uv[:, 0] - math.floor(0.5 * (u_min + u_max)), 0.002, 0.998)
            uv[:, 1] = np.clip(uv[:, 1] - math.floor(0.5 * (v_min + v_max)), 0.002, 0.998)
        else:
            uv[:, 0] = np.clip(np.mod(uv[:, 0], 1.0), 0.002, 0.998)
            uv[:, 1] = np.clip(np.mod(uv[:, 1], 1.0), 0.002, 0.998)
        tris = sm.indices.reshape(-1, 3)
        # Filter out degenerate bevel/edge-line triangles (tiny UV area)
        du = uv[tris, 0].max(axis=1) - uv[tris, 0].min(axis=1)
        dv = uv[tris, 1].max(axis=1) - uv[tris, 1].min(axis=1)
        keep = (du > 0.015) & (dv > 0.015)
        if not np.any(keep):
            keep = np.ones(len(tris), dtype=bool)
        tk = tris[keep]
        tri_x.append(sm.positions[tk, 0].mean(axis=1))
        tri_y.append(sm.positions[tk, 1].mean(axis=1))
        tri_u.append(uv[tk, 0].mean(axis=1))
        tri_v.append(uv[tk, 1].mean(axis=1))
        tri_vx.append(sm.positions[tk, 0])
        tri_vy.append(sm.positions[tk, 1])
        tri_vu.append(uv[tk, 0])
        tri_vv.append(uv[tk, 1])

    if not tri_x:
        return _make_oem_infotainment_ui(car_name, brand, width=size, height=size)

    tx = np.concatenate(tri_x)
    ty = np.concatenate(tri_y)
    vx = np.vstack(tri_vx)
    vy = np.vstack(tri_vy)
    vu = np.vstack(tri_vu)
    vv = np.vstack(tri_vv)

    # Split into driver instrument cluster vs center/passenger infotainment by 3D X proximity to steering wheel
    sw_x = float(sw_pivot[0])
    # Driver cluster sits behind steering wheel (within ~0.23m of sw_x, away from car center X=0)
    if sw_x <= -0.15:
        is_driver = tx < max(sw_x + 0.22, -0.155)
    elif sw_x >= 0.15:
        is_driver = tx > min(sw_x - 0.22, 0.155)
    else:
        is_driver = np.zeros(len(tx), dtype=bool)

    panels: list[tuple[str, np.ndarray]] = []
    if np.any(is_driver) and np.any(~is_driver):
        panels.append(("cluster", is_driver))
        panels.append(("center", ~is_driver))
    elif np.any(is_driver):
        panels.append(("cluster", is_driver))
    else:
        panels.append(("center", np.ones(len(tx), dtype=bool)))

    # If both panels overlap heavily in UV (>50% IoU), draw one clean full-canvas infotainment UI
    def _panel_uv_box(m: np.ndarray) -> tuple[float, float, float, float]:
        u_vals = vu[m].ravel()
        v_vals = vv[m].ravel()
        return (
            float(np.percentile(u_vals, 1)),
            float(np.percentile(v_vals, 1)),
            float(np.percentile(u_vals, 99)),
            float(np.percentile(v_vals, 99)),
        )

    if len(panels) == 2:
        b0 = _panel_uv_box(panels[0][1])
        b1 = _panel_uv_box(panels[1][1])
        ix0, iy0 = max(b0[0], b1[0]), max(b0[1], b1[1])
        ix1, iy1 = min(b0[2], b1[2]), min(b0[3], b1[3])
        inter = max(0.0, ix1 - ix0) * max(0.0, iy1 - iy0)
        a_min = max(1e-5, min((b0[2] - b0[0]) * (b0[3] - b0[1]), (b1[2] - b1[0]) * (b1[3] - b1[1])))
        if inter / a_min > 0.45:
            panels = [("center", np.ones(len(tx), dtype=bool))]

    for kind, mask in panels:
        u0, v0, u1, v1 = _panel_uv_box(mask)
        px0 = max(0, min(size - 16, int(math.floor(u0 * size))))
        py0 = max(0, min(size - 16, int(math.floor(v0 * size))))
        px1 = max(px0 + 16, min(size, int(math.ceil(u1 * size))))
        py1 = max(py0 + 16, min(size, int(math.ceil(v1 * size))))
        pw, ph = px1 - px0, py1 - py0
        if kind == "cluster":
            sub_im = _make_oem_instrument_cluster_ui(car_name, brand, width=pw, height=ph)
        else:
            sub_im = _make_oem_infotainment_ui(car_name, brand, width=pw, height=ph)
        # Auto-orient to match panel's actual (X -> U, Y -> V) UV mapping!
        px_v = vx[mask].ravel(); py_v = vy[mask].ravel()
        pu_v = vu[mask].ravel(); pv_v = vv[mask].ravel()
        if len(px_v) >= 3 and px_v.std() > 1e-4 and pu_v.std() > 1e-4:
            if float(np.corrcoef(px_v, pu_v)[0, 1]) < -0.25:
                sub_im = sub_im.transpose(Image.Transpose.FLIP_LEFT_RIGHT)
        if len(py_v) >= 3 and py_v.std() > 1e-4 and pv_v.std() > 1e-4:
            # Image Y=0 is top (higher 3D Y), so normal upright mapping has cor(y, v) < 0!
            if float(np.corrcoef(py_v, pv_v)[0, 1]) > 0.25:
                sub_im = sub_im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
        canvas.paste(sub_im, (px0, py0))
    return canvas


def _make_fallback_wheel_mesh(radius: float = 0.30, width: float = 0.23, is_tyre: bool = True) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Generate a clean cylindrical fallback wheel/tyre mesh if AC car lacked WHEEL_LF geometry."""
    segs = 24
    r_outer = radius if is_tyre else radius * 0.72
    r_inner = radius * 0.70 if is_tyre else 0.03
    angles = np.linspace(0.0, 2.0 * math.pi, segs, endpoint=False)
    verts, norms, uvs, tris = [], [], [], []
    # Outer barrel
    for i, a in enumerate(angles):
        cy, cz = math.cos(a), math.sin(a)
        verts.append([0.0, r_outer * cy, r_outer * cz])
        norms.append([0.0, cy, cz])
        uvs.append([i / segs, 0.0])
        verts.append([width, r_outer * cy, r_outer * cz])
        norms.append([0.0, cy, cz])
        uvs.append([i / segs, 1.0])
    for i in range(segs):
        j = (i + 1) % segs
        a, b, c, d = i * 2, i * 2 + 1, j * 2, j * 2 + 1
        tris.extend([a, c, b, b, c, d])
    # Outer face disc (at X = 0.0, facing -X)
    base = len(verts)
    verts.append([0.0, 0.0, 0.0]); norms.append([-1.0, 0.0, 0.0]); uvs.append([0.5, 0.5])
    for a in angles:
        cy, cz = math.cos(a), math.sin(a)
        verts.append([0.0, r_outer * cy, r_outer * cz])
        norms.append([-1.0, 0.0, 0.0])
        uvs.append([0.5 + 0.45 * cy, 0.5 + 0.45 * cz])
    for i in range(segs):
        j = (i + 1) % segs
        tris.extend([base, base + 1 + j, base + 1 + i])
    return (
        np.array(verts, dtype=np.float32),
        np.array(norms, dtype=np.float32),
        np.array(uvs, dtype=np.float32),
        np.array(tris, dtype=np.uint32),
    )


def _make_fallback_caliper_mesh(radius: float = 0.17, x_inboard: float = 0.12) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Generate a sculpted performance brake caliper arc sitting neatly on the rear-upper quadrant of the rotor."""
    segs = 8
    angles = np.linspace(-0.35, 0.75, segs + 1)
    r_in = radius * 0.72
    r_out = radius * 1.12
    x0 = max(0.03, x_inboard - 0.035)
    x1 = x_inboard + 0.035
    verts, norms, uvs, tris = [], [], [], []
    for i, a in enumerate(angles):
        cy, cz = math.sin(a), math.cos(a)
        pts = [
            ([x0, r_out * cy, r_out * cz], [-0.5, cy, cz]),
            ([x1, r_out * cy, r_out * cz], [0.5, cy, cz]),
            ([x1, r_in * cy, r_in * cz], [0.5, -cy, -cz]),
            ([x0, r_in * cy, r_in * cz], [-0.5, -cy, -cz]),
        ]
        for p, n in pts:
            nl = math.sqrt(n[0] ** 2 + n[1] ** 2 + n[2] ** 2) or 1.0
            verts.append(p)
            norms.append([n[0] / nl, n[1] / nl, n[2] / nl])
            uvs.append([0.5, 0.5])
    for i in range(segs):
        b0 = i * 4
        b1 = (i + 1) * 4
        for s in range(4):
            sn = (s + 1) % 4
            tris.extend([b0 + s, b1 + s, b0 + sn, b0 + sn, b1 + s, b1 + sn])
    tris.extend([0, 2, 1, 0, 3, 2])
    be = segs * 4
    tris.extend([be + 0, be + 1, be + 2, be + 0, be + 2, be + 3])
    return (
        np.array(verts, dtype=np.float32),
        np.array(norms, dtype=np.float32),
        np.array(uvs, dtype=np.float32),
        np.array(tris, dtype=np.uint32),
    )


def _make_glow_quad(center: tuple[float, float, float], half_w: float, half_h: float, facing_z: float) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Create a small flush rear/front mesh quad (used ONLY as a last-resort brake lens fallback)."""
    cx, cy, cz = center
    nz = 1.0 if facing_z >= 0 else -1.0
    p = np.array(
        [
            [cx - half_w, cy - half_h, cz + nz * 0.015],
            [cx + half_w, cy - half_h, cz + nz * 0.015],
            [cx + half_w, cy + half_h, cz + nz * 0.015],
            [cx - half_w, cy + half_h, cz + nz * 0.015],
        ],
        dtype=np.float32,
    )
    n = np.tile(np.array([[0.0, 0.0, nz]], dtype=np.float32), (4, 1))
    uv = np.array([[0.0, 1.0], [1.0, 1.0], [1.0, 0.0], [0.0, 0.0]], dtype=np.float32)
    idx = np.array([0, 1, 2, 0, 2, 3] if nz > 0 else [0, 2, 1, 0, 3, 2], dtype=np.uint32)
    return p, n, uv, idx


def _make_ground_glow_quad(
    x_in: float,
    x_out: float,
    z_near: float,
    z_far: float,
    u_in: float,
    u_out: float,
    v_near: float,
    v_far: float,
    y_ground: float = 0.028,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Create a stock Silvia S15-accurate horizontal ground light pool quad at Y=+0.028m."""
    p = np.array(
        [
            [x_in, y_ground, z_near],
            [x_out, y_ground, z_near],
            [x_out, y_ground, z_far],
            [x_in, y_ground, z_far],
        ],
        dtype=np.float32,
    )
    n = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (4, 1))
    uv = np.array(
        [[u_in, v_near], [u_out, v_near], [u_out, v_far], [u_in, v_far]],
        dtype=np.float32,
    )
    e1 = p[1] - p[0]
    e2 = p[2] - p[0]
    ny = float(e1[2] * e2[0] - e1[0] * e2[2])
    idx = np.array([0, 1, 2, 0, 2, 3] if ny > 0.0 else [0, 2, 1, 0, 3, 2], dtype=np.uint32)
    return p, n, uv, idx


_EV_SINGLE_SPEED_RE = re.compile(
    r"(?:^|[_\-\s/])("
    r"ev|bev|electric|electriccar|xiaomi|su7|yu7|tesla|plaid|cybertruck|model[_\-\s]?[3sxy]|"
    r"nio|et5|et7|ec6|es6|es8|ep9|zeekr|yangwang|u9|denza|z9gt|byd|"
    r"rimac|nevera|evija|emeya|eletre|cyberster|ff91|faraday|airev|"
    r"voyah|chaselight|lixiang|liauto|xpeng|aion|hyperssr|avatr|luxeed|stelato|"
    r"lucid|rivian|polestar|battista|aspark|ioniq|ev6|formula[_\-\s]?e|"
    r"id[_\-\s]?r|spark[_\-\s]?odyssey|hiphi|songl"
    r")(?:$|[_\-\s/0-9])",
    re.I,
)
# Models that in real life ONLY exist as 1-speed electric/EREV direct-drive (fixes AC mods where
# authors lazily pasted a 6/8-speed donor drivetrain.ini, e.g., Lixiang L9 with a BMW ZF-8HP ini).
_STRICT_1SPD_EV_MODELS_RE = re.compile(
    r"(?:^|[_\-\s/])("
    r"xiaomi|su7|yu7|tesla|plaid|cybertruck|model[_\-\s]?[3sxy]|"
    r"nio|et5|et7|ec6|es6|es8|ep9|zeekr|yangwang|u9|rimac|nevera|evija|"
    r"cyberster|ff91|faraday|airev|lixiang|liauto|voyah|chaselight|"
    r"xpeng|hyperssr|avatr|luxeed|stelato|lucid|rivian|battista|aspark|"
    r"formula[_\-\s]?e|id[_\-\s]?r|spark[_\-\s]?odyssey|hiphi|songl"
    r")(?:$|[_\-\s/0-9])",
    re.I,
)
_EV_TWO_SPEED_RE = re.compile(
    r"(?:^|[_\-\s/])(taycan|e[_\-]?tron[_\-\s]?gt|mission[_\-\s]?[rx])(?:$|[_\-\s/0-9])",
    re.I,
)
_ICE_OVERRIDE_RE = re.compile(
    r"(?:^|[_\-\s/])(kart|petrol|gasoline|turbo|drift|v6|v8|v10|v12|4g63|rotary|dm[_\-]?i|phev|hybrid|r18)(?:$|[_\-\s/0-9])",
    re.I,
)


def _extract_ac_physics(
    data_ini: dict[str, str],
    ui_meta: dict[str, Any],
    car_dir_name: str = "",
) -> dict[str, Any]:
    """Extract normalized per-car throttle, brake, power, mass, top-speed, real gearbox & EV metadata from AC data."""
    car_ini = ac_kn5.parse_ac_ini(data_ini.get("car.ini", ""))
    brk_ini = ac_kn5.parse_ac_ini(data_ini.get("brakes.ini", ""))
    drv_ini = ac_kn5.parse_ac_ini(data_ini.get("drivetrain.ini", ""))
    eng_ini = ac_kn5.parse_ac_ini(data_ini.get("engine.ini", ""))

    def _f(val: str | None, default: float) -> float:
        if not val:
            return default
        m = re.search(r"[-+]?\d+(?:\.\d+)?", str(val))
        return float(m.group(0)) if m else default

    mass_kg = _f(car_ini.get("BASIC", {}).get("TOTALMASS"), 0.0)
    if mass_kg < 80.0:
        mass_kg = _f(ui_meta.get("specs", {}).get("weight"), 1450.0)
    mass_kg = max(140.0, min(3500.0, mass_kg))

    brake_tq = _f(brk_ini.get("DATA", {}).get("MAX_TORQUE"), 0.0)
    if brake_tq < 50.0:
        brake_tq = 2800.0

    drivetrain = (drv_ini.get("TRACTION", {}).get("TYPE") or "RWD").strip().upper()
    if drivetrain not in ("FWD", "RWD", "AWD", "AWD2"):
        drivetrain = "RWD"

    gears_sec = drv_ini.get("GEARS", {})
    raw_gear_cnt = _f(gears_sec.get("COUNT"), -1.0)
    has_ac_gears = 1.0 <= raw_gear_cnt <= 9.0
    gear_count = int(round(raw_gear_cnt)) if has_ac_gears else 6

    min_rpm = _f(eng_ini.get("ENGINE_DATA", {}).get("MINIMUM"), 800.0)
    max_rpm = _f(eng_ini.get("ENGINE_DATA", {}).get("LIMITER"), 7000.0)

    ui_name = str(ui_meta.get("name", ""))
    ui_tags = " ".join(str(x) for x in ui_meta.get("tags", [])) if isinstance(ui_meta.get("tags"), list) else ""
    car_combo = f"{car_dir_name} {ui_name} {ui_tags}"
    has_ice_override = bool(_ICE_OVERRIDE_RE.search(car_combo))
    has_ev_2spd_kw = bool(_EV_TWO_SPEED_RE.search(car_combo))
    has_ev_1spd_kw = bool(_EV_SINGLE_SPEED_RE.search(car_combo))
    has_strict_1spd_ev = bool(_STRICT_1SPD_EV_MODELS_RE.search(car_combo))

    if has_ac_gears:
        if gear_count == 1:
            # 1-speed direct drive (Xiaomi SU7/YU7 GT, Tesla Plaid, BYD, NIO, MG Cyberster, etc.)
            # Keep petrol rental karts 1-speed in physics (gears=1) without labeling them electric.
            is_ev = not bool(re.search(r"(?:^|[_\-\s/])(kart|petrol|gasoline)(?:$|[_\-\s/0-9])", car_combo, re.I))
        elif gear_count == 2:
            # 2-speed EV transmission (Porsche Taycan, Audi RS e-tron GT, etc.): NEVER collapse to 1 or inflate to 6!
            is_ev = (min_rpm <= 50.0) or (max_rpm >= 11500.0) or has_ev_2spd_kw or (has_ev_1spd_kw and not has_ice_override)
        elif has_strict_1spd_ev and not has_ice_override and not has_ev_2spd_kw:
            # Override lazily-copied multi-gear donor drivetrain.ini on pure 1-speed EV / EREV models (e.g. Lixiang L9)
            gear_count = 1
            is_ev = True
        else:
            # 3..9 speed real multi-gear transmission (ICE / Hybrid, e.g., Lotus Evora, Evo IX, Audi R18 e-tron, BYD Qin Drift)
            is_ev = False
    else:
        if has_ev_2spd_kw and not has_ice_override:
            gear_count = 2
            is_ev = True
        elif has_ev_1spd_kw and not has_ice_override:
            gear_count = 1
            is_ev = True
        else:
            gear_count = 6
            is_ev = False

    # Extract normalized gear top-speed fractions in (0..1] ending at 1.0 (matches RR3 Gearbox::gearTopSpeedFractions)
    raw_ratios: list[float] = []
    for gi in range(1, gear_count + 1):
        rv = abs(_f(gears_sec.get(f"GEAR_{gi}"), 0.0))
        if rv > 1e-4:
            raw_ratios.append(rv)
    gear_fracs: list[float] = []
    if gear_count == 1:
        gear_fracs = [1.0]
    elif len(raw_ratios) == gear_count and all(raw_ratios[i] > raw_ratios[i + 1] * 1.02 for i in range(gear_count - 1)):
        top_r = raw_ratios[-1]
        for i, rv in enumerate(raw_ratios):
            fr = 1.0 if i == gear_count - 1 else (top_r / rv)
            if gear_count == 2 and i == 0:
                fr = max(0.28, min(0.68, fr))
            else:
                fr = max(0.14, min(0.98 if i < gear_count - 1 else 1.0, fr))
            gear_fracs.append(round(fr, 4))
    elif gear_count == 2:
        gear_fracs = [0.48, 1.0]
    else:
        for gi in range(1, gear_count + 1):
            t = float(gi - 1) / float(max(1, gear_count - 1))
            gear_fracs.append(round(0.26 + 0.74 * (t ** 1.22), 4))
        gear_fracs[-1] = 1.0

    peak_nm = 0.0
    peak_bhp = 0.0
    plut = data_ini.get("power.lut", "")
    for line in plut.splitlines():
        if "|" in line:
            parts = line.split("|", 1)
            rpm = _f(parts[0], 0.0)
            nm = _f(parts[1], 0.0)
            if rpm > 0 and nm > 0:
                peak_nm = max(peak_nm, nm)
                peak_bhp = max(peak_bhp, (rpm * nm) / 7127.0)
    raw_lut_bhp = peak_bhp
    raw_lut_nm = peak_nm
    turbo_boosts: list[float] = []
    for sec, kv in eng_ini.items():
        if sec.startswith("TURBO"):
            tb = _f(kv.get("MAX_BOOST"), 0.0)
            if tb > 5.0:
                tb = tb / 14.5  # Guard PSI typos in community AC mods (e.g. 18.2 PSI -> 1.25 bar)
            if tb > 0.02:
                turbo_boosts.append(min(2.4, tb))
    # Parallel twin-turbos (TURBO_0 + TURBO_1) share manifold pressure: use max(boost), NEVER sum!
    turbo_boost = max(turbo_boosts) if turbo_boosts else 0.0

    specs = ui_meta.get("specs", {}) if isinstance(ui_meta.get("specs"), dict) else {}
    ui_bhp = _f(specs.get("bhp"), 0.0)
    ui_nm = _f(specs.get("torque"), 0.0)
    ui_top = _f(specs.get("topspeed"), 0.0)
    # Hybrid/ERS/turbo race cars (F1, LMH, LMDh, LMP1) often store ICE-only base torque in power.lut
    # while ui_car.json specs / powerCurve / torqueCurve report combined ICE + MGU-K system output!
    curve_bhp = 0.0
    curve_nm = 0.0
    for pt in ui_meta.get("powerCurve", []) if isinstance(ui_meta.get("powerCurve"), list) else []:
        if isinstance(pt, (list, tuple)) and len(pt) >= 2:
            v = _f(pt[1], 0.0)
            if 10.0 <= v <= 2100.0:
                curve_bhp = max(curve_bhp, v)
    for pt in ui_meta.get("torqueCurve", []) if isinstance(ui_meta.get("torqueCurve"), list) else []:
        if isinstance(pt, (list, tuple)) and len(pt) >= 2:
            r_c, t_c = _f(pt[0], 0.0), _f(pt[1], 0.0)
            if r_c > 0 and 10.0 <= t_c <= 2800.0:
                curve_nm = max(curve_nm, t_c)
                curve_bhp = max(curve_bhp, (r_c * t_c) / 7127.0)
    best_ui_bhp = max(ui_bhp if 25.0 <= ui_bhp <= 2100.0 else 0.0, curve_bhp if curve_bhp <= 2100.0 else 0.0)
    best_ui_nm = max(ui_nm if 25.0 <= ui_nm <= 2800.0 else 0.0, curve_nm if curve_nm <= 2800.0 else 0.0)
    # Apply turbo boost ONLY if power.lut is not already at/above the car's advertised ui_car.json BHP!
    already_boosted_lut = best_ui_bhp >= 40.0 and raw_lut_bhp >= best_ui_bhp * 0.72
    if turbo_boost > 0.05 and peak_bhp > 0.0 and not already_boosted_lut:
        peak_bhp *= 1.0 + min(1.35, turbo_boost * 0.65)
        peak_nm *= 1.0 + min(1.35, turbo_boost * 0.65)
    if best_ui_bhp > peak_bhp * 1.12:
        peak_bhp = best_ui_bhp
    elif best_ui_bhp >= 40.0 and peak_bhp > best_ui_bhp * 1.35:
        # Guard against AC street/drift mods whose engine.ini turbo boost double-multiplies an already-boosted power.lut!
        peak_bhp = best_ui_bhp
    if best_ui_nm > peak_nm * 1.12:
        peak_nm = best_ui_nm
    elif best_ui_nm >= 40.0 and peak_nm > best_ui_nm * 1.45:
        peak_nm = best_ui_nm
    peak_bhp = min(peak_bhp, 2100.0)
    peak_nm = min(peak_nm, 2800.0)
    if peak_bhp < 10.0:
        peak_bhp = 260.0
    if peak_nm < 10.0:
        peak_nm = 340.0

    is_race_cls = str(ui_meta.get("class", "")).strip().lower() == "race"
    if ui_top < 40.0:
        base_v = 166.0 if is_race_cls else 145.0
        exp_v = 0.38 if is_race_cls else 0.36
        ui_top = min(375.0, max(70.0, base_v * (peak_bhp / 120.0) ** exp_v))

    donor_p2w = 250.0 / 1.240
    car_p2w = peak_bhp / max(0.15, mass_kg / 1000.0)
    power_scale = max(0.45, min(2.40, (car_p2w / donor_p2w) ** 0.60))

    donor_b2w = 2200.0 / 1240.0
    car_b2w = brake_tq / mass_kg
    brake_scale = max(0.55, min(2.00, (car_b2w / donor_b2w) ** 0.55))

    return {
        "mass_kg": round(mass_kg, 1),
        "bhp": round(peak_bhp, 1),
        "torque_nm": round(peak_nm, 1),
        "brake_torque_nm": round(brake_tq, 1),
        "max_rpm": int(round(max_rpm)),
        "gears": gear_count,
        "is_ev": bool(is_ev),
        "gear_fracs": gear_fracs,
        "top_speed_kmh": round(ui_top, 1),
        "drivetrain": drivetrain,
        "power_scale": round(power_scale, 3),
        "brake_scale": round(brake_scale, 3),
    }


def _parse_ext_config_emissives(car_dir: pathlib.Path) -> tuple[set[str], set[str]]:
    """Parse CSP extension/ext_config.ini [EMISSIVE_LIGHT_*] and [EMISSIVE_BRAKE_*] mesh names."""
    l_names: set[str] = set()
    b_names: set[str] = set()
    ep = car_dir / "extension" / "ext_config.ini"
    if not ep.is_file():
        return l_names, b_names
    try:
        parsed = ac_kn5.parse_ac_ini(ep.read_text(encoding="utf-8", errors="replace"))
        for sec, kv in parsed.items():
            raw_n = kv.get("NAME", "")
            if not raw_n:
                continue
            names = [x.strip().upper() for x in raw_n.split(",") if x.strip()]
            if "EMISSIVE_BRAKE" in sec or "BRAKE" in kv.get("INPUT", "").upper():
                b_names.update(names)
            elif "EMISSIVE_LIGHT" in sec or "EMISSIVE_HEADLIGHT" in sec or "HEADLIGHT" in kv.get("INPUT", "").upper():
                l_names.update(names)
    except Exception:
        pass
    return l_names, b_names




_RALLY_EXCLUDE_RE = re.compile(
    r"(?:^|[_\-\s/])(rx7|rx-7|rx8|rx-8|fxx|gt3|gt4|gte|gt2|gt1|lmh|lmdh|lmu|lmp|f1|formula|evora|dtm|tcr|nascar|kart)(?:$|[_\-\s/0-9])",
    re.I,
)
_RALLY_WRC_RE = re.compile(
    r"(?:^|[_\-\s/])(wrc|rally1|rally2|rally3|rally_?r5|s2000_rally)(?:$|[_\-\s/])",
    re.I,
)
_RALLY_GROUP_B_RE = re.compile(
    r"(?:^|[_\-\s/])(group_?b|gr_?b|group_?4|gr_?4|quattro_rally|sport_quattro_rally|stratos|delta_s4|rs200|205_t16|escort_mk1|escort_rs|308_gtb_group_4)(?:$|[_\-\s/0-9])",
    re.I,
)
_RALLY_DAKAR_RE = re.compile(
    r"(?:^|[_\-\s/])(dakar|baja|safari|raid|sherpa_racing|maz_racing|spark_odyssey|bronco_2069)(?:$|[_\-\s/0-9])",
    re.I,
)
_RALLY_STREET_RE = re.compile(
    r"(?:^|[_\-\s/])(rally|rallye|rallyx|rallycross|gravel|pikes_peak|celica_st185|celica_gt_?four|wrx|impreza|sti_s209|22b|lancer_evo|lan_evo|mitsubishi_evolution|evo_?iii|evo_?iv|evo_?v|evo_?vi|evo_?vii|evo_?viii|evo_?ix|evo_?x|evo8|evo9|evoix|integrale|delta_hf)(?:$|[_\-\s/0-9])",
    re.I,
)


def _classify_rally_metadata(
    mod_id: str,
    display_name: str,
    ui_meta: dict[str, Any] | None = None,
    drivetrain: str = "RWD",
) -> tuple[str, int, str]:
    """Return (normalized_drivetrain, is_rally_int, rally_class) for Switch mod.json."""
    dt_raw = (drivetrain or "RWD").strip().upper()
    if dt_raw in ("AWD", "AWD2", "4WD"):
        norm_dt = "AWD"
    elif dt_raw == "FWD":
        norm_dt = "FWD"
    else:
        norm_dt = "RWD"

    tags = ""
    if isinstance(ui_meta, dict) and isinstance(ui_meta.get("tags"), list):
        tags = " ".join(str(x) for x in ui_meta["tags"])
    blob_id = f"{mod_id} {display_name}"
    blob_all = f"{blob_id} {tags}"

    if _RALLY_WRC_RE.search(blob_id) or (
        _RALLY_WRC_RE.search(blob_all) and not _RALLY_EXCLUDE_RE.search(blob_id)
    ):
        return norm_dt, 1, "wrc"
    if _RALLY_GROUP_B_RE.search(blob_id) or (
        _RALLY_GROUP_B_RE.search(blob_all) and not _RALLY_EXCLUDE_RE.search(blob_id)
    ):
        return norm_dt, 1, "group_b"
    if _RALLY_DAKAR_RE.search(blob_id) or (
        _RALLY_DAKAR_RE.search(blob_all) and not _RALLY_EXCLUDE_RE.search(blob_id)
    ):
        return norm_dt, 1, "dakar"
    if not _RALLY_EXCLUDE_RE.search(blob_id) and _RALLY_STREET_RE.search(blob_id):
        return norm_dt, 1, "rally_street"
    return norm_dt, 0, "none"


def resolve_car_kn5(car_dir: pathlib.Path) -> pathlib.Path:
    """Pick the LOD_0 model file of an AC car folder.

    lods.ini wins when it names an existing file; otherwise the largest
    non-collider, non-LOD .kn5 in the folder is used.
    """
    car_dir = pathlib.Path(car_dir)
    data_ini = ac_kn5.load_ac_car_data(car_dir)
    lods_ini = ac_kn5.parse_ac_ini(data_ini.get("lods.ini", ""))
    kn5_name = lods_ini.get("LOD_0", {}).get("FILE", "")
    if kn5_name and (car_dir / kn5_name).is_file():
        return car_dir / kn5_name
    cands = [
        p for p in car_dir.glob("*.kn5")
        if "collider" not in p.name.lower() and "_lod_" not in p.name.lower()
    ]
    if not cands:
        cands = list(car_dir.glob("*.kn5"))
    cands.sort(key=lambda p: p.stat().st_size, reverse=True)
    if not cands:
        raise FileNotFoundError(f"No .kn5 model found in AC car folder: {car_dir}")
    return cands[0]

def convert_ac_car(
    source_path: pathlib.Path,
    output_root: pathlib.Path,
    donor: str = DEFAULT_DONOR_CAR,
    skin: str | None = None,
    mod_id: str | None = None,
    max_tex_dim: int = 2048,
    texconv_path: pathlib.Path | None = None,
    progress_cb=None,
    kn5_override: pathlib.Path | None = None,
) -> dict[str, Any]:
    """Convert an Assetto Corsa car mod into a complete RR3 Switch car mod package.

    kn5_override lets the caller swap in a different model file for the same
    car - used by the CSP decryptor to hand over a decrypted KN5 while the
    physics, skins and metadata keep coming from the original car folder.
    """
    def log(msg: str) -> None:
        if progress_cb:
            progress_cb(msg)
        else:
            print(msg)

    src = pathlib.Path(source_path).resolve()
    if src.is_file() and src.suffix.lower() == ".kn5":
        car_dir = src.parent
        kn5_path = src
    elif src.is_dir():
        car_dir = src
        kn5_path = resolve_car_kn5(car_dir)
    else:
        raise FileNotFoundError(f"AC car source not found: {src}")

    if kn5_override is not None:
        override = pathlib.Path(kn5_override).resolve()
        if not override.is_file():
            raise FileNotFoundError(f"KN5 override not found: {override}")
        kn5_path = override
    else:
        env_info = ac_kn5_csp.detect_envelope_file(kn5_path)
        if env_info is not None:
            log(f"[CSP] Auto-decrypting protected car KN5 {kn5_path.name} (enc_version={env_info[1]})...")
            cache_dir = pathlib.Path(output_root) / ".csp_decrypt" / car_dir.name
            rep, reused = ac_kn5_csp.decrypt_kn5_cached(kn5_path, out_dir=cache_dir)
            if not rep.rebuilt_kn5:
                raise RuntimeError("CSP car decryption failed: " + "; ".join(rep.notes))
            kn5_path = pathlib.Path(rep.rebuilt_kn5)
            log(f"[CSP] Decrypted -> {kn5_path.name} (reused={reused}, meshes={rep.meshes_patched}/{rep.meshes_in_body})")

    data_ini = ac_kn5.load_ac_car_data(car_dir)
    ui_meta = ac_kn5.read_ui_json(car_dir / "ui" / "ui_car.json")
    chosen_skin, skin_overrides = load_skin_overrides(car_dir, skin)

    display_name = str(ui_meta.get("name") or car_dir.name)
    brand = str(ui_meta.get("brand") or "")
    final_mod_id = sanitize_mod_id(mod_id or car_dir.name)
    if donor not in DONOR_CAR_PRESETS:
        log(f"[warn] Custom donor {donor!r} not in preset table; emitting standard file set.")

    log(f"[AC->RR3 Car] Parsing {kn5_path.name} ({display_name}, skin={chosen_skin})...")
    kn5 = ac_kn5.parse_kn5(kn5_path, load_textures=True)
    tc = texconv_path or m3g.find_texconv()

    # Read lights.ini + CSP extension/ext_config.ini to know exact headlight & brake-light object names
    lights_ini = ac_kn5.parse_ac_ini(data_ini.get("lights.ini", ""))
    light_mesh_names: set[str] = set()
    brake_mesh_names: set[str] = set()
    for sec, kv in lights_ini.items():
        if sec.startswith("LIGHT") and "NAME" in kv:
            light_mesh_names.add(kv["NAME"].strip().upper())
        elif sec.startswith("BRAKE") and "NAME" in kv:
            brake_mesh_names.add(kv["NAME"].strip().upper())
    ext_l, ext_b = _parse_ext_config_emissives(car_dir)
    light_mesh_names.update(ext_l)
    brake_mesh_names.update(ext_b)

    physics_meta = _extract_ac_physics(data_ini, ui_meta, car_dir_name=car_dir.name)
    has_cockpit_hr = any("COCKPIT_HR" in (n.parent_path + "/" + n.name).upper() for n in kn5.meshes if n.active and n.visible)

    # Detect generic Blender/3DS auto-numbered node prefixes (e.g. Temerario's 292 'GrilleAlpha9_Geo_lodA.xxx' nodes)
    # so spurious substrings like 'grill' in node names NEVER misclassify windows or drop cockpit trim!
    # Guard against suppressing real semantic part stems like 'interior', 'int', 'geo_cockpit_hr_sub', 'seat', etc.
    _semantic_stem_keep = (
        "int", "cockpit", "dash", "seat", "door", "body", "roof", "pillar",
        "mirror", "light", "steer", "wheel", "window", "glass", "chrome", "black", "carbon",
    )
    _stem_mats: dict[str, set[int]] = {}
    _stem_cnt: dict[str, int] = {}
    for _n in kn5.meshes:
        _st = _node_name_stem(_n.name.lower())
        if _st:
            _stem_cnt[_st] = _stem_cnt.get(_st, 0) + 1
            _stem_mats.setdefault(_st, set()).add(_n.material_id)
    generic_name_stems: set[str] = {
        st
        for st, cnt in _stem_cnt.items()
        if cnt >= 20
        and len(_stem_mats.get(st, ())) >= 6
        and not any(tok in st for tok in _semantic_stem_keep)
    }

    # Decode raw embedded/skin textures & composite AC ksPerPixelMultiMap txDiffuse * txDetail
    raw_tex_cache: dict[str, Image.Image] = {}
    decoded_tex_cache: dict[str, Image.Image] = {}

    def _load_raw_tex_rgba(tname: str) -> Image.Image | None:
        if not tname:
            return None
        lk = tname.lower()
        if lk in raw_tex_cache:
            return raw_tex_cache[lk]
        raw_bytes = skin_overrides.get(lk)
        if raw_bytes is None:
            tx = kn5.textures.get(tname)
            if tx is None:
                for k, v in kn5.textures.items():
                    if k.lower() == lk:
                        tx = v
                        break
            if tx is not None:
                raw_bytes = tx.data
        if not raw_bytes:
            return None
        im = m3g.decode_image_bytes(raw_bytes, filename_hint=tname, texconv_path=tc).convert("RGBA")
        raw_tex_cache[lk] = im
        return im

    blank_screen_tkeys: set[str] = set()

    def get_material_image(mat: ac_kn5.Kn5Material, slot: str = "ext") -> tuple[str, Image.Image]:
        tname = mat.diffuse_texture
        use_det = float(mat.properties.get("useDetail", (0.0,))[0]) >= 0.5
        det_name = mat.textures.get("txDetail", "") if use_det else ""
        is_int_slot = slot in ("interior", "steering_wheel")
        is_tyre_slot = slot == "wheel_fl_tyre"
        mat_l = mat.name.lower()
        sh_l = mat.shader.lower()
        is_chrome_silver = (
            ("reflection" in sh_l or "multimap" in sh_l)
            and any(k in mat_l for k in ("chrome", "silver", "metal", "alum", "steer_badge", "badge_silver"))
            and not any(k in mat_l for k in ("black", "dark", "rubber", "plastic"))
        )
        is_mirror_glass_mat = (
            slot == "mirror_glass"
            or (
                is_int_slot
                and (
                    "mirror" in mat_l
                    or "rearview" in mat_l
                    or "houshi" in mat_l
                    or "jingzi" in mat_l
                    or "mirror" in (tname or "").lower()
                )
                and not any(
                    k in mat_l
                    for k in (
                        "plastic", "black", "carbon", "chrome", "paint", "body", "rubber",
                        "base", "housing", "frame", "trim", "cover", "cap", "shell", "mount", "arm", "stalk",
                    )
                )
            )
        )
        is_display_mat = is_int_slot and not is_mirror_glass_mat and _is_true_display_material("", mat_l, (tname or "").lower(), mat)
        # Include mat_l disambiguator when texture is a generic placeholder (e.g. none.dds / white.dds)
        # so dark blackBRF stalks and white painted trim NEVER alias to the same cached tile!
        is_generic_tex = (tname or "").lower() in ("none.dds", "null.dds", "white.dds", "blank.dds", "default.dds")
        tag = (
            f"{'__int' if is_int_slot else ''}"
            f"{'__mirg' if is_mirror_glass_mat else ''}"
            f"{'__disp' if is_display_mat else ''}"
            f"{'__tyre' if is_tyre_slot else ''}"
            f"{'__chr' if is_chrome_silver else ''}"
            f"{'__m_' + mat_l if is_generic_tex else ''}"
        )
        tkey = (
            f"{tname.lower()}__det_{det_name.lower()}{tag}"
            if tname
            else f"__mat_{mat_l}{tag}"
        )
        if tkey in decoded_tex_cache:
            return tkey, decoded_tex_cache[tkey]

        if is_mirror_glass_mat:
            im_out = _make_mirror_glass_tex(256, 128)
            decoded_tex_cache[tkey] = im_out
            return tkey, im_out

        diff_im = _load_raw_tex_rgba(tname) if tname else None
        if diff_im is None:
            rgb = _material_fallback_rgba(mat)[:3]
            im_out = Image.new("RGB", (64, 64), rgb)
            decoded_tex_cache[tkey] = im_out
            return tkey, im_out

        arr = np.asarray(diff_im, dtype=np.float32)  # (H, W, 4), BEFORE any resize!
        rgb = arr[:, :, :3] / 255.0
        alpha = arr[:, :, 3:4] / 255.0

        # Reject flat tangent-space purple normal maps accidentally bound directly to txDiffuse
        # (e.g. az3d_ferrari_12_cilindri mat=bluesteering binding txDiffuse='flat_nm.dds' RGB=(128,128,255)!)
        _tn_diff_l = (tname or "").lower()
        if is_int_slot and not is_display_mat and not is_mirror_glass_mat:
            _dm_diff = rgb.reshape(-1, 3).mean(axis=0)
            _ds_diff = float(rgb.std())
            _is_nm_diffuse = (
                any(k in _tn_diff_l for k in ("flat_nm", "_nm.", "_nm_", "detail_nm", "_nrm."))
                or (
                    float(_dm_diff[2]) > 0.78
                    and abs(float(_dm_diff[0]) - 0.50) < 0.14
                    and abs(float(_dm_diff[1]) - 0.50) < 0.14
                    and _ds_diff < 0.08
                )
            )
            if _is_nm_diffuse:
                if "blue" in mat_l:
                    rgb = np.broadcast_to(np.array([0.15, 0.22, 0.34], dtype=np.float32), rgb.shape).copy()
                elif "red" in mat_l:
                    rgb = np.broadcast_to(np.array([0.46, 0.12, 0.12], dtype=np.float32), rgb.shape).copy()
                else:
                    rgb = np.full_like(rgb, 0.16)

        # Auto-replace genuinely blank black CSP Android Auto / infotainment screen placeholders
        # (e.g. SU7 Max 1AMo.dds mean=1.2, Wuling rgba000000ff.dds, Geely Zhongkong hei, TCR Lynk lcd)
        # with UV-panel-fitted OEM UI, AND repair partial-black CSP Lua widget holes inside already-lit
        # infotainment screens (e.g. SU7 Ultra screen.dds left 1/3 black column + dark album square)!
        _scr_txt = f"{mat_l} {(tname or '').lower()}"
        is_true_screen_canvas = (
            is_int_slot
            and (
                any(k in _scr_txt for k in ("mon", "screen", "display", "lcd", "oled", "zhongkong", "navi", "android", "tablet", "infotainment"))
                or mat_l.strip() == "dash"
            )
            and not any(
                k in _scr_txt
                for k in (
                    "plastic", "frame", "bezel", "knob", "button", "carbon", "chrome", "paint",
                    "transparente", "glass_disp", "housing", "trim", "rubber",
                    "leather", "alcantara", "stitch",
                )
            )
        )
        if is_true_screen_canvas:
            scr_mean = float(rgb.mean())
            scr_std = float(rgb.std())
            scr_pct_lit = float((rgb.max(axis=2) > 0.14).mean())
            # Replace BOTH blank-black (e.g. SU7 Max 1AMo.dds) AND uniform flat white/grey AO-only
            # CSP placeholder screens (e.g. Ferrari Purosangue NaviPass AO_ScreenPuroPass.dds RGB=255!)
            # with a crisp dark-mode OEM infotainment UI!
            is_flat_blank_placeholder = (scr_std < 0.022 and float((rgb.max(axis=2) - rgb.min(axis=2)).mean()) < 0.03)
            if (scr_mean < 0.022 and scr_pct_lit < 0.030) or is_flat_blank_placeholder:
                blank_screen_tkeys.add(tkey)
                im_out = _make_oem_infotainment_ui(display_name, brand, width=1024, height=512)
                decoded_tex_cache[tkey] = im_out
                return tkey, im_out
            else:
                repaired_scr = _repair_partial_black_screen_holes(diff_im, display_name, brand)
                rgb = np.asarray(repaired_scr, dtype=np.float32) / 255.0

        # AC ksPerPixelMultiMap / carpaint compositing (matches AC HLSL `lerp(diff*det, diff, diff.a)`):
        # txDiffuse.a = 0.0 -> 100% apply txDetail color (e.g. AO-only bodyWL.dds * metal_detail.dds).
        # txDiffuse.a = 1.0 -> 0% apply txDetail, keep txDiffuse.rgb verbatim (e.g. full-color race
        # liveries like Ferrari 499P ext_skin.dds where txDetail is carbon_fiber2.dds for exposed areas!).
        det_im = _load_raw_tex_rgba(det_name) if det_name else None
        # Reject misbound purple normal maps (e.g. Bentley Piano_Black binding flat_nm.dds RGB=(128,128,255)!)
        # and bogus chrome detail maps on matte rubber/plastic/leather/Alcantara (e.g. Bentley Rubber_Black_Matt -> chrome.dds)!
        if det_im is not None and det_name:
            _dn_l = det_name.lower()
            _det_probe = np.asarray(det_im.convert("RGB").resize((16, 16), Image.Resampling.BILINEAR), dtype=np.float32) / 255.0
            _dm_p = _det_probe.mean(axis=(0, 1))
            _is_nm_detail = (
                any(k in _dn_l for k in ("flat_nm", "_nm.", "_nm_", "normal", "_nrm", "_bump", "detail_nm"))
                or (float(_dm_p[2]) > 0.78 and abs(float(_dm_p[0]) - 0.50) < 0.14 and abs(float(_dm_p[1]) - 0.50) < 0.14)
            )
            _is_bogus_chrome_detail = (
                is_int_slot
                and any(k in _dn_l for k in ("chrome", "cromo"))
                and any(k in mat_l for k in ("rubber", "matte", "matt", "plastic", "leather", "alcantara", "carpet", "cloth", "fabric", "piano", "black"))
                and not is_chrome_silver
            )
            if _is_nm_detail or _is_bogus_chrome_detail:
                det_im = None
        # Fix AC dark plastic/black materials that bind a flat 4x4 white placeholder (none.dds) and rely
        # on low ksDiffuse (e.g. Lynk & Co 03+ blackBRF mirror stalks: none.dds RGB=255, ksDiffuse=0.10)!
        if det_im is None and not is_display_mat and float(rgb.std()) < 0.015 and float(rgb.mean()) > 0.88:
            kd_prop = mat.properties.get("ksDiffuse")
            kd_val = float(kd_prop[0]) if kd_prop is not None else 0.5
            is_dark_named = (
                any(k in mat_l for k in ("black", "dark", "carbon", "rubber", "matte", "charcoal", "shadow", "heise"))
                and not any(k in mat_l for k in ("white", "silver", "chrome", "light", "bright", "glass"))
            )
            if is_dark_named or kd_val <= 0.20:
                tone = max(0.11, min(0.22, kd_val * 0.85 + 0.06))
                rgb = np.full_like(rgb, tone)
        if is_display_mat:
            # Self-lit dashboard clusters, gauges & infotainment screens (rendered via v_TexCoord1 u1=8.5
            # post-shadow emissive in next_shaders.cpp):
            # - NEVER blow out already-bright infotainment UIs (e.g. SU7 Ultra HyperOS screen.dds) to #FFFFFF!
            # - Gently lift dim backlit gauges while keeping pure black OLED bezels crisp black.
            cmax = rgb.max(axis=2, keepdims=True)
            lit_px = rgb[cmax[:, :, 0] > 0.08]
            lit_p85 = float(np.percentile(lit_px, 85)) if len(lit_px) >= 16 else 0.0
            lit_mean = float(lit_px.mean()) if len(lit_px) >= 16 else 0.0
            lit_gate = np.clip((cmax - 0.04) / 0.12, 0.0, 1.0)
            if lit_p85 > 0.58:
                # Already-bright infotainment / map / UI screen: preserve rich colors & zero daylight clip!
                rgb = np.clip(rgb * 0.92, 0.0, 0.94)
            elif lit_mean < 0.40:
                rgb = np.clip(rgb * (1.0 + 0.22 * lit_gate) + 0.03 * lit_gate * (1.0 - rgb), 0.0, 0.94)
            else:
                rgb = np.clip(rgb * (1.0 + 0.08 * lit_gate), 0.0, 0.94)
        elif det_im is not None:
            det_rgb_arr = np.asarray(det_im.convert("RGB"), dtype=np.float32) / 255.0
            det_mean = det_rgb_arr.reshape(-1, 3).mean(axis=0)  # (3,)
            a_mean = float(alpha.mean())
            w = 1.0 - alpha
            # Gentle AO lift for interior plastics/fabrics (with full shadows.bin sunlight restored,
            # avoid double-lifting that washes out dark trim into flat grey).
            if is_int_slot:
                is_roof_liner = any(k in mat_l for k in ("roof", "headliner", "ceiling", "pillar"))
                if is_roof_liner:
                    ao_rgb = np.power(np.clip(rgb, 0.0, 1.0), 0.58)
                    det_lifted = np.clip(det_mean * 1.35 + 0.16, 0.35, 0.95)
                else:
                    ao_rgb = np.power(np.clip(rgb, 0.0, 1.0), 0.74)
                    # Honor dark AC interior Alcantara/suede/carbon materials (e.g. Daytona SP3 'alca'
                    # ksDiffuse=0.30 + alcnt2.dds RGB=134) so dark charcoal dashboards NEVER glow silver-white!
                    ka_i = float(mat.properties.get("ksAmbient", (0.45,))[0])
                    kd_i = float(mat.properties.get("ksDiffuse", (0.45,))[0])
                    det_chroma = float(det_mean.max() - det_mean.min())
                    if kd_i <= 0.36 and ka_i <= 0.36 and float(det_mean.mean()) > 0.38 and det_chroma < 0.08:
                        ac_int_gain = max(0.36, min(0.88, (0.45 * ka_i + 0.55 * kd_i) * 1.85))
                        det_lifted = np.clip(det_mean * ac_int_gain, 0.12, 0.55)
                    else:
                        det_lifted = np.clip(det_mean * 1.18 + 0.05, 0.14, 1.0)
                if (
                    (not is_chrome_silver)
                    and a_mean > 0.94
                    and ("ao" in (tname or "").lower() or any(k in mat_l for k in ("piano", "black", "veneer", "plastic", "leather", "dark")))
                    and (float(det_mean.mean()) < 0.28 or (kd_i <= 0.05 and ka_i <= 0.05))
                ):
                    det_tint = (
                        np.clip(det_mean, 0.08, 0.28)
                        if float(det_mean.mean()) > 0.03
                        else np.array([0.11, 0.11, 0.12], dtype=np.float32)
                    )
                    rgb = np.power(np.clip(rgb, 0.0, 1.0), 0.80) * det_tint[None, None, :]
                else:
                    rgb = ao_rgb * (1.0 - w + w * det_lifted[None, None, :])
            else:
                # When txDiffuse is a greyscale AO map tinted by txDetail (alpha < 0.96, e.g. metal_detail),
                # lift dark CSP metallic details (e.g. Lynk & Co 03 00_red [64,0,0]) while preserving true hue!
                if a_mean < 0.96:
                    det_use = det_mean.copy()
                    det_max = float(det_use.max())
                    det_chroma = float(det_use.max() - det_use.min())
                    if slot == "ext" and det_chroma > 0.08 and 0.12 < det_max < 0.44:
                        det_use = np.clip(det_use * (0.58 / det_max), 0.0, 0.95)
                    chroma_diff = float(np.abs(rgb.max(axis=2) - rgb.min(axis=2)).mean())
                    ao_rgb = np.power(np.clip(rgb, 0.0, 1.0), 0.72) if chroma_diff < 0.06 else rgb
                    rgb = ao_rgb * (1.0 - w + w * det_use[None, None, :])
                else:
                    # alpha == 1.0 everywhere -> full-color livery; keep pure txDiffuse.rgb verbatim!
                    rgb = rgb * (1.0 - w + w * det_mean[None, None, :])
        elif is_tyre_slot:
            # Normalize overbright white bump/tread maps (e.g. Faraday Future FF91 thread.jpg RGB=237!)
            # into realistic dark charcoal rubber while preserving tread relief!
            if float(rgb.mean()) > 0.38:
                g = rgb[:, :, 0] * 0.299 + rgb[:, :, 1] * 0.587 + rgb[:, :, 2] * 0.114
                g_min, g_max = float(g.min()), float(g.max())
                g_norm = (g - g_min) / max(g_max - g_min, 1e-4)
                rubber = 0.10 + 0.08 * g_norm
                rgb = np.stack([rubber, rubber, rubber * 1.02], axis=2)
        elif is_chrome_silver:
            # AC reflective chrome/silver badges (e.g. Ext_badge_silver "五菱宏光", Steer_badge)
            # store a dark neutral grey diffuse (e.g. RGB=96) and rely on AC Fresnel reflection.
            # Lift low-chroma mid-grey smoothly to crisp brushed chrome silver (~210).
            mean_rgb = rgb.mean(axis=(0, 1))
            chroma = float(mean_rgb.max() - mean_rgb.min())
            if chroma < 0.08 and float(mean_rgb.mean()) < 0.65:
                rgb = np.clip(rgb * 1.35 + 0.34, 0.0, 0.92)
        elif is_int_slot:
            # Keep crisp black gauge faces & explicit piano-black deep while lifting crushed matte charcoal
            # headliners/A-pillars/Alcantara (e.g. SU7/Bentley/Purosangue RGB 16..26) gently to >= ~32/255
            # so A-pillar/headliner form stays visible instead of crushing to #000000!
            _im_mean = float(rgb.mean())
            _is_piano_or_gauge = any(k in mat_l for k in ("piano", "gloss_black", "black_gloss", "gauge", "screen")) or "gauge" in (tname or "").lower()
            if _im_mean < 0.14 and not _is_piano_or_gauge:
                rgb = np.clip(rgb * 1.32 + 0.105, 0.0, 1.0)
            elif _im_mean < 0.25 and not _is_piano_or_gauge:
                rgb = np.clip(rgb * 1.20 + 0.055, 0.0, 1.0)

        # Universal white-AO interior calibration + AO gutter inpainting (applies BOTH with and without txDetail!):
        # 1. Chrome/metal interior *_AO maps (e.g. Bentley STD_Metal_Chrome_Clear_low_AO.png, int_Chrome):
        #    fill pure-black unmapped UV gutters with foreground median & remap monochrome [0..1] zebra AO
        #    into smooth realistic brushed/satin metal [0.42..0.72] (eliminates jagged silver/black blotches!).
        _tname_l_ao = (tname or "").lower()
        if is_int_slot and is_chrome_silver and ("ao" in _tname_l_ao) and not is_display_mat:
            _luma_ch = rgb[:, :, 0] * 0.299 + rgb[:, :, 1] * 0.587 + rgb[:, :, 2] * 0.114
            _fg_ch = _luma_ch > 0.05
            if np.any(_fg_ch):
                _fg_med = float(np.median(_luma_ch[_fg_ch]))
                if float((~_fg_ch).mean()) > 0.03:
                    _luma_ch = np.where(_fg_ch, _luma_ch, _fg_med)
            _ch_chroma = float(np.abs(rgb.max(axis=2) - rgb.min(axis=2)).mean())
            if _ch_chroma < 0.08:
                _s_lo = 0.42 if any(k in mat_l for k in ("satin", "brushed", "dark", "matte", "steel", "alum")) else 0.48
                _s_val = np.clip(_s_lo + 0.24 * np.clip(_luma_ch, 0.0, 1.0), _s_lo, 0.74)
                rgb = np.stack([_s_val, _s_val, np.clip(_s_val * 1.02, 0.0, 0.76)], axis=2)

        # 2. Dark/matte/piano white-AO maps (e.g. Bentley STD_GENERIC_Satin_Black_low_AO.png kd=0.05,
        #    STD_Plastic_K29_GRAINED_BLACK_low_AO.png kd=0.0, dashao.dds): darken & inpaint black UV gutters!
        if is_int_slot and not any(
            k in mat_l for k in ("roof", "headliner", "ceiling", "white", "beige", "cream", "tan", "silver", "chrome", "grey_light", "gauge", "screen", "lcd", "display", "hud", "dial", "meter", "emissive", "badge", "logo", "sticker", "decal")
        ) and not any(k in _tname_l_ao for k in ("gauge", "screen", "lcd", "hud", "dial", "logo", "white")):
            ka_i2 = float(mat.properties.get("ksAmbient", (0.45,))[0])
            kd_i2 = float(mat.properties.get("ksDiffuse", (0.45,))[0])
            _nz_m = rgb.mean(axis=2) > 0.04
            _fg_rgb = rgb[_nz_m] if np.any(_nz_m) else rgb.reshape(-1, 3)
            _fg_mean = float(_fg_rgb.mean())
            res_chroma = float(np.abs(_fg_rgb.max(axis=1) - _fg_rgb.min(axis=1)).mean())
            is_ao_dash = ("ao" in _tname_l_ao) or any(
                k in mat_l for k in ("dash", "bumpdash", "bump_dash", "mottled", "plastic", "carpet", "leather", "alcantara", "cloth")
            )
            _is_black_ao_named = ("ao" in _tname_l_ao) and any(
                k in mat_l for k in ("satin_black", "grained_black", "matt_black", "black_matt", "piano_black", "black_gloss", "gloss_black", "int_black")
            )
            if (not is_chrome_silver) and res_chroma < 0.06 and _fg_mean > 0.22 and (
                (kd_i2 <= 0.08) or (_is_black_ao_named and _fg_mean > 0.40)
            ):
                if np.any(_nz_m) and float((~_nz_m).mean()) > 0.03:
                    _med_rgb = np.median(_fg_rgb, axis=0)
                    rgb = np.where(_nz_m[:, :, None], rgb, _med_rgb[None, None, :])
                ao_gain = max(0.11, min(0.24, 0.13 / max(_fg_mean, 0.22)))
                rgb = np.clip(rgb * ao_gain, 0.0, 0.24)
            elif res_chroma < 0.055 and _fg_mean > 0.58 and ((kd_i2 <= 0.36 and ka_i2 <= 0.42) or (is_ao_dash and _fg_mean > 0.65)):
                if np.any(_nz_m) and float((~_nz_m).mean()) > 0.03:
                    _med_rgb = np.median(_fg_rgb, axis=0)
                    rgb = np.where(_nz_m[:, :, None], rgb, _med_rgb[None, None, :])
                ao_gain = max(0.20, min(0.42, (0.40 * ka_i2 + 0.60 * kd_i2) * 0.85))
                rgb = np.clip(rgb * ao_gain, 0.0, 0.42)

        # 3. Universal interior crushed-#000000 charcoal floor (runs AFTER txDetail compositing so dark
        #    AO/Alcantara/headliner/A-pillar/piano materials with txDetail like Ferrari Purosangue
        #    AlcantaraMainRoof, Leather_Forth, Leather_Third, PianoBlack_InteriorBig NEVER crush to #000000!):
        if is_int_slot and not is_display_mat and not is_mirror_glass_mat and not any(
            k in f"{mat_l} {_tname_l_ao}" for k in ("gauge", "dial", "speedo", "tacho", "cluster", "screen", "lcd", "display", "hud")
        ):
            if any(k in mat_l for k in ("piano", "gloss_black", "black_gloss")):
                rgb = np.clip(np.maximum(rgb, 0.070), 0.070, 1.0)
            elif (
                any(k in mat_l for k in ("alcantara", "suede", "headliner", "roof", "ceiling", "pillar", "fabric", "cloth", "alcnt"))
                or (not is_chrome_silver and float(rgb.mean()) < 0.16)
            ):
                rgb = np.clip(rgb * 0.78 + 0.22, 0.22, 1.0)
            elif not is_chrome_silver:
                rgb = np.clip(rgb * 0.92 + 0.085, 0.085, 1.0)

        out_u8 = np.clip(np.rint(rgb * 255.0), 0, 255).astype(np.uint8)
        im_out = Image.fromarray(out_u8, mode="RGB")
        decoded_tex_cache[tkey] = im_out
        return tkey, im_out

    # Find AC dummies in RR3 space (-x, y, -z)
    dummies_rr3: dict[str, np.ndarray] = {}
    for d in kn5.dummies:
        p = d.world_pos
        dummies_rr3[d.name.upper()] = np.array([-p[0], p[1], -p[2]], dtype=np.float64)

    # First pass: classify meshes & transform to RR3 space
    buckets: dict[str, list[SubMeshData]] = {
        "ext": [],
        "misc": [],
        "lights": [],
        "windows": [],
        "interior": [],
        "mirror_glass": [],
        "steering_wheel": [],
        "wheel_fl_rim": [],
        "wheel_fl_tyre": [],
        "wheel_fl_rotor": [],
        "caliper_fl": [],
    }
    mat_images: dict[str, Image.Image] = {}

    def _append_node_to_bucket(node: ac_kn5.Kn5MeshNode, mat: ac_kn5.Kn5Material, slot: str) -> None:
        pos, nrm, uv, idx = ac_to_rr3_mesh(node)
        if len(idx) < 3 or len(pos) < 3:
            return
        # Skip transparent floating interior & steering-wheel decals, stitches, logos, glass covers & AR-HUD quads
        # (e.g. SU7 Ultra 'HUD' hud.dds 97.9% + SW mark.dds 95.3%, Purosangue glass_screen_stwheel 100% +
        # stitch_stwheel 89.6% + EmissiveButoane 69.4%, M4 GT3 fanatec.dds 95.4%) that would render as opaque slabs
        # on RR3's opaque mm_int / mm_sw shaders!
        if (
            slot in ("interior", "steering_wheel")
            and (mat.alpha_tested or mat.blend_mode != 0 or node.transparent)
            and ("multimap" not in mat.shader.lower())
            and mat.diffuse_texture
        ):
            _mat_l_i = mat.name.strip().lower()
            _tname_l_i = (mat.diffuse_texture or "").strip().lower()
            _node_l_i = node.name.strip().lower()
            _comb_i = f"{_node_l_i} {_mat_l_i} {_tname_l_i}"
            _is_glass_cover_ov = any(k in _comb_i for k in ("glass_screen", "screen_glass", "lcd_glass", "dash_glass", "gauge_glass", "cluster_glass", "ext_glass", "glass_clear"))
            _is_keep_disp_or_mir = (
                (not _is_glass_cover_ov)
                and any(k in _comb_i for k in (
                    "screen", "gauge", "cluster", "lcd", "oled", "disp", "speedo", "tacho",
                    "navi", "mon", "mirror", "clock", "dial", "meter", "yibiao", "zhongkong",
                    "phud", "hud1", "hud_main", "dash_hud", "shift_led", "rpm_led", "int_led",
                ))
                and _mat_l_i != "hud"
                and _tname_l_i not in ("hud.dds", "hud.png")
            )
            if not _is_keep_disp_or_mir:
                _dec_im = _load_raw_tex_rgba(mat.diffuse_texture)
                if _dec_im is not None:
                    _dec_a = np.asarray(_dec_im, dtype=np.uint8)[:, :, 3]
                    if float(np.mean(_dec_a < 20)) >= 0.65:
                        return
        tkey, im = get_material_image(mat, slot=slot)
        # Skip ONLY explicit reflection/sticker/overlay sheets (keep mat="inside" temporarily so the
        # outward-normal AABB deduplicator below can pick whichever sheet actually faces outward — some AC
        # mods like SU7 Max swap outer/inner winding between 1_BlackGlass01 and 1_BlackGlass002!).
        if slot == "windows":
            _wl = f"{node.name.lower()} {mat.name.lower()} {(mat.diffuse_texture or '').lower()}"
            _ml_w = mat.name.lower().strip()
            if (
                "int_glass_reflex" in _wl
                or "insideglass" in _wl
                or _ml_w.startswith("int_wind")
                or "wind_int" in _ml_w
                or "glass_int" in _ml_w
                or "sticer" in _wl
                or "sticker" in _wl
            ):
                return
        mat_images[tkey] = im
        # Make rearview & side mirror glass double-sided so inward-facing Cockpit Cam NEVER back-face culls it!
        if slot == "interior" and "__mirg" in tkey and len(idx) >= 3:
            v_cnt = len(pos)
            t_orig = idx.reshape(-1, 3)
            t_back = t_orig[:, [0, 2, 1]] + v_cnt
            pos = np.vstack([pos, pos - nrm * np.float32(0.0006)])
            nrm = np.vstack([nrm, -nrm])
            uv = np.vstack([uv, uv])
            idx = np.concatenate([t_orig.reshape(-1), t_back.reshape(-1)]).astype(np.uint32)
        _brk_l = f"{node.name.lower()} {mat.name.lower()} {(mat.diffuse_texture or '').lower()}"
        _is_disp_pbr = ("__disp" in tkey) or _is_true_display_material(
            node.name.lower(), mat.name.lower(), (mat.diffuse_texture or "").lower(), mat
        )
        is_prio = (
            ("__mirg" in tkey)
            or _is_disp_pbr
            or _is_display_or_priority_material(
                node.name.lower(), mat.name.lower(), (mat.diffuse_texture or "").lower(), mat
            )
        )
        _pbr_uv1 = (
            _classify_interior_pbr_uv1(
                node.name.lower(), mat.name.lower(), (mat.diffuse_texture or "").lower(),
                mat, is_display_mat=_is_disp_pbr, slot=slot,
            )
            if slot in ("interior", "steering_wheel", "misc", "ext")
            else (0.5, 0.5)
        )
        buckets[slot].append(
            SubMeshData(
                positions=pos,
                normals=nrm,
                uvs=uv,
                indices=idx,
                tex_key=tkey,
                name=node.name,
                is_rear_brake=(
                    node.name.upper() in brake_mesh_names
                    or any(k in _brk_l for k in ("brake", "tail", "shachedeng", "weideng", "diweishachedeng"))
                ),
                is_priority_tex=is_prio,
                mat_name=mat.name,
                is_alpha=bool(node.transparent or mat.blend_mode in (1, 2) or mat.alpha_tested),
                pbr_uv1=_pbr_uv1,
            )
        )

    for node in kn5.meshes:
        if not node.active or not node.visible or not node.renderable:
            continue
        if node.material_id < 0 or node.material_id >= len(kn5.materials):
            continue
        mat = kn5.materials[node.material_id]
        slot = _classify_ac_car_mesh(
            node, mat, light_mesh_names, brake_mesh_names,
            has_cockpit_hr=has_cockpit_hr, generic_name_stems=generic_name_stems,
        )
        if slot == "skip":
            continue
        _append_node_to_bucket(node, mat, slot)

    # Rescue COCKPIT_HR meshes exported with active=False ONLY when 0 active COCKPIT_HR meshes existed
    # (e.g. hipole_vento_aria_gt3_2023 exports its entire 87-mesh 79.6k-vert COCKPIT_HR with active=False,
    # whereas active-COCKPIT_HR cars like asrc_clio_cup_5 / ks_ferrari_296_gt3 only hide AC HUD digit quads!).
    if not has_cockpit_hr:
        _has_inactive_hr = any(
            (not n.active) and n.visible and n.renderable and "COCKPIT_HR" in (n.parent_path + "/" + n.name).upper()
            for n in kn5.meshes
        )
        if _has_inactive_hr:
            _skip_inact_toks = ("cinture_on", "__lr", "_lr", "fuel_", "lapcont", "fake0", "lastlap", "delta")
            for node in kn5.meshes:
                if node.active or not node.visible or not node.renderable:
                    continue
                if "COCKPIT_HR" not in (node.parent_path + "/" + node.name).upper():
                    continue
                if any(tk in node.name.lower() for tk in _skip_inact_toks):
                    continue
                if node.material_id < 0 or node.material_id >= len(kn5.materials):
                    continue
                mat = kn5.materials[node.material_id]
                slot = _classify_ac_car_mesh(
                    node, mat, light_mesh_names, brake_mesh_names,
                    has_cockpit_hr=True, generic_name_stems=generic_name_stems,
                )
                if slot in ("interior", "mirror_glass", "steering_wheel"):
                    _append_node_to_bucket(node, mat, slot)

    # Rescue STEER_HR meshes exported with active=False (AC toggles COCKPIT_HR/STEER_HR at runtime,
    # e.g. hipole_vento_aria_gt3_2023) when no active steering wheel was found!
    if not buckets["steering_wheel"]:
        for node in kn5.meshes:
            if not node.visible or not node.renderable:
                continue
            if node.material_id < 0 or node.material_id >= len(kn5.materials):
                continue
            mat = kn5.materials[node.material_id]
            slot = _classify_ac_car_mesh(
                node, mat, light_mesh_names, brake_mesh_names,
                has_cockpit_hr=has_cockpit_hr, generic_name_stems=generic_name_stems,
            )
            if slot == "steering_wheel":
                _append_node_to_bucket(node, mat, "steering_wheel")

    # Deduplicate stacked identical-AABB window sheets (e.g. outer + inner + tint layers with same bbox)
    # AND guarantee every kept exterior glass pane faces strictly OUTWARD (gl_FrontFacing == 1) so
    # RR3 renders real glossy sky/horizon Fresnel glass reflections + clear see-through into the cabin
    # (never back-face culled into an invisible "missing roof/window" and never alpha-stacked murky!).
    if buckets["windows"]:
        w_all_pts = np.vstack([sm.positions for sm in buckets["windows"] if len(sm.positions)])
        if len(w_all_pts):
            # Reference point strictly inside lower cabin center: outward normals on windshield (-Z,+Y),
            # rear glass (+Z,+Y), roof (+Y), and left/right doors (±X) ALL have strongly positive dot products!
            cab_ref = np.array([
                0.0,
                float(np.percentile(w_all_pts[:, 1], 10)) - 0.18,
                0.5 * (float(w_all_pts[:, 2].min()) + float(w_all_pts[:, 2].max())),
            ], dtype=np.float32)
        else:
            cab_ref = np.array([0.0, 0.70, 0.10], dtype=np.float32)

        def _window_outward_score(sm: SubMeshData) -> float:
            if len(sm.indices) < 3 or len(sm.positions) < 3:
                return 0.0
            tris_w = sm.indices.reshape(-1, 3)
            v0, v1, v2 = sm.positions[tris_w[:, 0]], sm.positions[tris_w[:, 1]], sm.positions[tris_w[:, 2]]
            fn = np.cross(v1 - v0, v2 - v0)
            fl = np.linalg.norm(fn, axis=1, keepdims=True)
            valid = fl[:, 0] > 1e-8
            if not np.any(valid):
                return 0.0
            fn_u = fn[valid] / fl[valid]
            tc = (v0[valid] + v1[valid] + v2[valid]) * (1.0 / 3.0)
            dv = tc - cab_ref[None, :]
            dl = np.linalg.norm(dv, axis=1, keepdims=True) + 1e-6
            return float(np.sum(fn_u * (dv / dl), axis=1).mean())

        dedup_win: list[SubMeshData] = []
        seen_boxes: list[tuple[np.ndarray, np.ndarray, float]] = []
        for sm in buckets["windows"]:
            if len(sm.positions) == 0:
                continue
            wmin = sm.positions.min(axis=0)
            wmax = sm.positions.max(axis=0)
            out_score = _window_outward_score(sm)
            replaced = False
            is_dup = False
            for idx_b, (smin, smax, sout) in enumerate(seen_boxes):
                if float(np.max(np.abs(wmin - smin))) < 0.06 and float(np.max(np.abs(wmax - smax))) < 0.06:
                    is_dup = True
                    if out_score > sout + 0.02:
                        seen_boxes[idx_b] = (wmin, wmax, out_score)
                        dedup_win[idx_b] = sm
                        replaced = True
                    break
            if not is_dup and not replaced:
                seen_boxes.append((wmin, wmax, out_score))
                dedup_win.append(sm)

        # Drop any leftover pure-inward "inside" sheet without a matching outer sheet, or flip single-sheet
        # exterior panes whose winding was accidentally exported inverted (so glass NEVER disappears!).
        fixed_win: list[SubMeshData] = []
        for sm, (_smin, _smax, sout) in zip(dedup_win, seen_boxes):
            ml_w = sm.mat_name.lower().strip()
            if sout < -0.05:
                if ml_w in ("inside", "glass_in", "in_glass", "int_glass", "window_in", "windows_in"):
                    continue
                # Flip inverted winding & normals so outward-facing optical glass renders with Fresnel!
                t_f = sm.indices.reshape(-1, 3).copy()
                t_f[:, [1, 2]] = t_f[:, [2, 1]]
                sm = SubMeshData(
                    sm.positions, -sm.normals, sm.uvs, t_f.reshape(-1),
                    sm.tex_key, sm.name, is_rear_brake=sm.is_rear_brake,
                    is_priority_tex=sm.is_priority_tex, mat_name=sm.mat_name,
                )
            fixed_win.append(sm)
        buckets["windows"] = fixed_win

    # Discard disconnected author stray/trash meshes far outside the vehicle envelope
    # (e.g. honda_nsx_hellspec base_wtemp_002 at y=-136.75m, peetube_vw_jetta_gt Object1319..1323 at x=-17.09m!)
    is_long_vehicle = (
        "WHEEL_LF" in dummies_rr3
        and "WHEEL_LR" in dummies_rr3
        and abs(float(dummies_rr3["WHEEL_LR"][2] - dummies_rr3["WHEEL_LF"][2])) > 4.5
    )
    if not is_long_vehicle:
        for bk in ("ext", "misc", "interior", "windows", "lights"):
            cleaned_bk = []
            for sm in buckets[bk]:
                if len(sm.positions) >= 3:
                    pmin = sm.positions.min(axis=0)
                    pmax = sm.positions.max(axis=0)
                    # Entire disconnected mesh sits far outside normal vehicle envelope
                    if (
                        float(pmax[0]) < -3.5 or float(pmin[0]) > 3.5
                        or float(pmax[1]) < -1.5 or float(pmin[1]) > 4.5
                        or float(pmax[2]) < -5.5 or float(pmin[2]) > 5.5
                    ):
                        continue
                cleaned_bk.append(sm)
            buckets[bk] = cleaned_bk

    # Whole-car lateral X-centering when all 4 wheel hubs share a consistent global X offset
    # (fixes honda_civic_type_rfk2 +7.1cm and idp2nd_evo_iii_gsr_kyoichi_sudo -6.0cm!)
    if all(k in dummies_rr3 for k in ("WHEEL_LF", "WHEEL_RF", "WHEEL_LR", "WHEEL_RR")):
        cx_f = 0.5 * (float(dummies_rr3["WHEEL_LF"][0]) + float(dummies_rr3["WHEEL_RF"][0]))
        cx_r = 0.5 * (float(dummies_rr3["WHEEL_LR"][0]) + float(dummies_rr3["WHEEL_RR"][0]))
        cx_avg = 0.5 * (cx_f + cx_r)
        if abs(cx_f - cx_r) < 0.035 and 0.035 < abs(cx_avg) < 0.30:
            for lst in buckets.values():
                for sm in lst:
                    sm.positions = sm.positions.copy()
                    sm.positions[:, 0] -= np.float32(cx_avg)
            for k in list(dummies_rr3.keys()):
                dummies_rr3[k] = dummies_rr3[k] + np.array([-cx_avg, 0.0, 0.0])

    # Fallback if car had unusual material names and nothing hit "ext"
    if not buckets["ext"] and buckets["misc"]:
        buckets["ext"] = buckets["misc"]
        buckets["misc"] = []

    # Compute grounding offset Y so tires sit flush on Y = 0.000m
    wheel_y_pts = []
    for k in ("wheel_fl_tyre", "wheel_fl_rim"):
        for sm in buckets[k]:
            wheel_y_pts.append(sm.positions[:, 1])
    if wheel_y_pts:
        y_ground = float(np.concatenate(wheel_y_pts).min())
    else:
        all_y = [sm.positions[:, 1] for lst in buckets.values() for sm in lst if len(sm.positions)]
        y_ground = float(np.concatenate(all_y).min()) if all_y else 0.0

    # Shift all meshes & dummies vertically by -y_ground
    for lst in buckets.values():
        for sm in lst:
            sm.positions = sm.positions.copy()
            sm.positions[:, 1] -= y_ground
    for k in list(dummies_rr3.keys()):
        dummies_rr3[k] = dummies_rr3[k] + np.array([0.0, -y_ground, 0.0])

    # Compute overall car body bounding box in grounded RR3 space
    body_pts = [
        sm.positions
        for k in ("ext", "misc", "lights", "windows", "interior", "mirror_glass")
        for sm in buckets[k]
        if len(sm.positions)
    ]
    if body_pts:
        bp = np.vstack(body_pts)
        bmin, bmax = bp.min(axis=0), bp.max(axis=0)
    else:
        bmin = np.array([-0.92, 0.12, -2.20], dtype=np.float32)
        bmax = np.array([0.92, 1.32, 2.20], dtype=np.float32)

    # Motorcycle floating rider-helmet guard (e.g. 2sloww_hayabusa Object_4..32 at y=1.11..1.34):
    # strip compact detached meshes floating strictly above the bike fairing/windscreen in the rider head zone!
    if float(bmax[0] - bmin[0]) < 0.90 and ("HUB_F" in dummies_rr3 or "HUB_R" in dummies_rr3):
        for bk in ("ext", "misc", "interior", "windows"):
            kept_m = []
            for sm in buckets[bk]:
                if len(sm.positions) >= 3:
                    py_min = float(sm.positions[:, 1].min())
                    pz_span = float(sm.positions[:, 2].max() - sm.positions[:, 2].min())
                    px_span = float(sm.positions[:, 0].max() - sm.positions[:, 0].min())
                    if py_min >= 1.04 and pz_span < 0.45 and px_span < 0.45:
                        continue
                kept_m.append(sm)
            buckets[bk] = kept_m
        body_pts = [sm.positions for k in ("ext", "misc", "lights", "windows", "interior", "mirror_glass") for sm in buckets[k] if len(sm.positions)]
        if body_pts:
            bp = np.vstack(body_pts)
            bmin, bmax = bp.min(axis=0), bp.max(axis=0)

    # Wheel geometry extraction, stray-mesh filtering & closed-fender arch clearance for _shared.m3g
    # Left front wheel center & outer face in RR3 space (Left = -X, Front = -Z)
    if "WHEEL_LF" in dummies_rr3:
        _dlf = dummies_rr3["WHEEL_LF"]
        for _wbk in ("wheel_fl_tyre", "wheel_fl_rim"):
            if buckets[_wbk]:
                _kept_w = [
                    sm for sm in buckets[_wbk]
                    if len(sm.positions) >= 3
                    and float(sm.positions[:, 0].mean()) < 0.0
                    and abs(float(sm.positions[:, 0].mean()) - float(_dlf[0])) <= 0.42
                    and abs(float(sm.positions[:, 2].mean()) - float(_dlf[2])) <= 0.58
                ]
                if _kept_w:
                    buckets[_wbk] = _kept_w

    # Parse real front tyre width from AC tyres.ini (if present) to guard against oversized/mis-scaled tyre meshes
    _tyres_ini_w: float | None = None
    _tyres_txt = data_ini.get("tyres.ini", "")
    if _tyres_txt:
        _tyres_parsed = ac_kn5.parse_ac_ini(_tyres_txt)
        for _tsec in ("FRONT", "FRONT_0", "FRONT_1"):
            _wraw = _tyres_parsed.get(_tsec, {}).get("WIDTH", "")
            if _wraw:
                try:
                    _wv = float(_wraw.split()[0].split(";")[0])
                    if 0.12 <= _wv <= 0.45:
                        _tyres_ini_w = _wv
                        break
                except ValueError:
                    pass

    fl_tyre_only = [sm.positions for sm in buckets["wheel_fl_tyre"] if len(sm.positions) >= 3]
    fl_all = fl_tyre_only if fl_tyre_only else [sm.positions for sm in buckets["wheel_fl_rim"] if len(sm.positions) >= 3]
    if fl_all:
        fl_pts = np.vstack(fl_all)
        fl_outer_x = float(np.percentile(fl_pts[:, 0], 0.5))  # most negative X = left outer sidewall
        fl_inner_x = float(np.percentile(fl_pts[:, 0], 99.5))
        fl_cy = 0.5 * (float(fl_pts[:, 1].min()) + float(fl_pts[:, 1].max()))
        fl_cz = 0.5 * (float(fl_pts[:, 2].min()) + float(fl_pts[:, 2].max()))
        fl_radius = max(0.18, 0.5 * (float(fl_pts[:, 1].max()) - float(fl_pts[:, 1].min())))
    elif "WHEEL_LF" in dummies_rr3:
        wpos = dummies_rr3["WHEEL_LF"]
        fl_radius = 0.32
        _hw0 = 0.5 * (_tyres_ini_w if _tyres_ini_w is not None else 0.22)
        fl_outer_x = float(wpos[0]) - _hw0
        fl_inner_x = float(wpos[0]) + _hw0
        fl_cy = float(wpos[1])
        fl_cz = float(wpos[2])
    else:
        fl_radius = 0.32
        fl_outer_x = float(bmin[0])
        fl_inner_x = fl_outer_x + 0.23
        fl_cy = fl_radius
        fl_cz = float(bmin[2]) * 0.62

    # Compute 4-wheel outer-sidewall anchor points directly from true visual FL outer sidewall (NEVER `d[0] - half_w`,
    # which pushed 95 AC mods +2..12cm outward through their painted fenders when the AC WHEEL_LF dummy sat off-center!)
    if fl_all and "WHEEL_LF" in dummies_rr3:
        _dlf = dummies_rr3["WHEEL_LF"]
        pt_w_fl = (fl_outer_x, max(0.11, fl_cy), float(_dlf[2]))
        if "WHEEL_LR" in dummies_rr3:
            _dlr = dummies_rr3["WHEEL_LR"]
            _bl_ox = fl_outer_x + (float(_dlr[0]) - float(_dlf[0]))
            pt_w_bl = (_bl_ox, max(0.11, fl_cy), float(_dlr[2]))
        else:
            pt_w_bl = (fl_outer_x, max(0.11, fl_cy), -fl_cz)
    else:
        def wheel_point(dummy_name: str, fallback: tuple[float, float, float], is_left: bool) -> tuple[float, float, float]:
            if dummy_name in dummies_rr3:
                d = dummies_rr3[dummy_name]
                half_w = max(0.06, min(0.18, 0.5 * abs(fl_inner_x - fl_outer_x)))
                ox = float(d[0]) - half_w if is_left else float(d[0]) + half_w
                wy = max(0.11, float(fl_cy) if fl_all else float(d[1]))
                return (ox, wy, float(d[2]))
            return fallback
        pt_w_fl = wheel_point("WHEEL_LF", (fl_outer_x, fl_cy, fl_cz), is_left=True)
        pt_w_bl = wheel_point("WHEEL_LR", (fl_outer_x, fl_cy, -fl_cz), is_left=True)

    pt_w_fr = (-pt_w_fl[0], pt_w_fl[1], pt_w_fl[2])
    pt_w_br = (-pt_w_bl[0], pt_w_bl[1], pt_w_bl[2])

    # Guard against motorcycles / degenerate wheel dummies collapsed at origin (e.g. 2sloww_hayabusa wheelbase=0.0!)
    # where FL.z == BL.z makes RR3's 4-wheel suspension chassis pose produce NaN -> black screen!
    if abs(pt_w_bl[2] - pt_w_fl[2]) < 0.35:
        if "HUB_F" in dummies_rr3 and "HUB_R" in dummies_rr3 and abs(float(dummies_rr3["HUB_R"][2] - dummies_rr3["HUB_F"][2])) >= 0.90:
            z_f = float(min(dummies_rr3["HUB_F"][2], dummies_rr3["HUB_R"][2]))
            z_r = float(max(dummies_rr3["HUB_F"][2], dummies_rr3["HUB_R"][2]))
        else:
            z_f = min(-0.55, float(bmin[2]) * 0.62)
            z_r = max(0.55, float(bmax[2]) * 0.62)
        ox_m = -max(0.34, abs(float(bmin[0])), abs(float(bmax[0])))
        wy_m = max(0.26, min(0.42, float(bmax[1]) * 0.28))
        pt_w_fl = (ox_m, wy_m, z_f)
        pt_w_fr = (-ox_m, wy_m, z_f)
        pt_w_bl = (ox_m, wy_m, z_r)
        pt_w_br = (-ox_m, wy_m, z_r)

    # Normalize left-front wheel/tyre/rotor/caliper meshes to RR3 _shared.m3g space:
    # outer face at X=0.0 extending to +width, centered at (Y=0, Z=0).
    # Allow real Dakar/off-road racing truck tires up to 0.74m radius (maz_racing 0.682m, sherpa 0.611m)
    # without shrinking them to 0.319m; if an extreme outlier still clamps, sync pt_w_*.y = eff_wheel_r
    # so the vehicle NEVER hovers in mid-air!
    w_scale_yz = 1.0 if 0.11 <= fl_radius <= 0.74 else (0.319 / max(fl_radius, 0.10))
    eff_wheel_r = fl_radius * w_scale_yz
    if abs(w_scale_yz - 1.0) > 1e-4:
        _dy_w_fix = float(pt_w_fl[1]) - max(0.11, eff_wheel_r)
        if _dy_w_fix > 0.02:
            pt_w_fl = (pt_w_fl[0], max(0.11, eff_wheel_r), pt_w_fl[2])
            pt_w_fr = (pt_w_fr[0], max(0.11, eff_wheel_r), pt_w_fr[2])
            pt_w_bl = (pt_w_bl[0], max(0.11, eff_wheel_r), pt_w_bl[2])
            pt_w_br = (pt_w_br[0], max(0.11, eff_wheel_r), pt_w_br[2])
    raw_fl_width = max(0.14, abs(fl_inner_x - fl_outer_x))

    # Systemic Exterior Body Safety Guard (prevents wing-only/empty mm_ext like lotus_2_eleven_gt4!):
    _ext_check_pts = [sm.positions for sm in buckets["ext"] if len(sm.positions) >= 3]
    _ext_z_span = 0.0
    if _ext_check_pts:
        _ecp = np.vstack(_ext_check_pts)
        _ext_z_span = float(_ecp[:, 2].max() - _ecp[:, 2].min())
    if _ext_z_span < 1.80 and buckets["misc"]:
        _promoted = []
        _kept_misc = []
        for _sm_m in buckets["misc"]:
            if len(_sm_m.positions) >= 40:
                _mz_span = float(_sm_m.positions[:, 2].max() - _sm_m.positions[:, 2].min())
                _my_max = float(_sm_m.positions[:, 1].max())
                if _mz_span >= 1.80 and _my_max >= 0.45 and not any(
                    k in _sm_m.name.lower() for k in ("underbody", "floor", "exhaust", "susp", "engine", "grille", "grill")
                ):
                    _promoted.append(_sm_m)
                    continue
            _kept_misc.append(_sm_m)
        if _promoted:
            buckets["ext"].extend(_promoted)
            buckets["misc"] = _kept_misc
            log(f"[AC->RR3 Car] Promoted {len(_promoted)} full-body submesh(es) from misc -> ext (prior ext Z-span={_ext_z_span:.2f}m)")

    # Systemic Inner Door-Card Rescue (fixes bmw_135i_2022_mlz door_dside_f_SUB5/7/9/10 & any AC mod whose
    # inner leather/Alcantara/AO door panels have custom material names that fell into buckets["ext"]!):
    # Identify the primary outer body paint texture(s) from hood/fender/roof meshes, then promote any door/cabin
    # submesh in buckets["ext"] that uses a DIFFERENT texture and sits inboard of the outer body skin into interior!
    if buckets["ext"] and float(bmax[0] - bmin[0]) >= 1.10:
        _outer_half_x = max(abs(float(bmin[0])), abs(float(bmax[0])), 0.85)
        _paint_tex_votes: dict[str, int] = {}
        for _sm_e in buckets["ext"]:
            if len(_sm_e.positions) < 20:
                continue
            _pe = _sm_e.positions
            # Outer hood/front-bumper/rear-bumper/fender skin reaches outside 91% of half-width or front/rear overhangs
            _is_outer_skin = (
                float(np.abs(_pe[:, 0]).max()) >= _outer_half_x * 0.92
                or float(_pe[:, 2].min()) < float(bmin[2]) + 0.45
                or float(_pe[:, 2].max()) > float(bmax[2]) - 0.45
            )
            if _is_outer_skin:
                _paint_tex_votes[_sm_e.tex_key] = _paint_tex_votes.get(_sm_e.tex_key, 0) + len(_sm_e.positions)
        _primary_paint_tex = max(_paint_tex_votes.items(), key=lambda kv: kv[1])[0] if _paint_tex_votes else ""
        if _primary_paint_tex:
            _rescued_door_int: list[SubMeshData] = []
            _kept_ext: list[SubMeshData] = []
            _rescue_skip_toks = (
                "hood", "bonnet", "engine", "xmas", "tree", "gift", "ornament", "star", "bell",
                "wing", "spoiler", "fender", "bumper", "trunk", "boot", "splitter", "diffuser",
                "exhaust", "wheel", "tyre", "tire", "rim", "caliper", "rotor", "brake", "chassis",
                "underbody", "grille", "grill", "plate", "license", "badge", "logo", "emblem",
            )
            for _sm_e in buckets["ext"]:
                _pe = _sm_e.positions
                if len(_pe) >= 20 and _sm_e.tex_key != _primary_paint_tex:
                    _n_l = _sm_e.name.lower()
                    if any(t in _n_l for t in _rescue_skip_toks):
                        _kept_ext.append(_sm_e)
                        continue
                    _max_ax = float(np.abs(_pe[:, 0]).max())
                    _z0_e, _z1_e = float(_pe[:, 2].min()), float(_pe[:, 2].max())
                    _y1_e = float(_pe[:, 1].max())
                    _in_cabin_z = (_z0_e > max(float(bmin[2]) + 1.15, -1.05)) and (_z1_e < min(float(bmax[2]) - 0.85, 1.35))
                    _in_cabin_y = _y1_e <= min(1.65, float(bmax[1]) * 0.90)
                    _is_door_or_inboard = (
                        ("door" in _n_l and _max_ax < _outer_half_x * 0.92 and "door_dside_r" not in _n_l and "door_pside_r" not in _n_l)
                        or (_in_cabin_z and _in_cabin_y and len(_pe) <= 35000 and _max_ax < _outer_half_x * 0.84)
                    )
                    if _is_door_or_inboard:
                        _rescued_door_int.append(_sm_e)
                        continue
                _kept_ext.append(_sm_e)
            if _rescued_door_int and _kept_ext:
                buckets["ext"] = _kept_ext
                buckets["interior"].extend(_rescued_door_int)
                log(
                    f"[AC->RR3 Car] Rescued {len(_rescued_door_int)} inner door/cabin submesh(es) "
                    f"({sum(len(s.positions) for s in _rescued_door_int):,} verts) from ext -> interior"
                )

    # Systemic Closed-Fender Wheel-Arch Clearance Guard (fixes BMW 135i & 120+ lowered/poking AC closed-body mods!):
    # In AC, car bodies are lifted by car.ini GRAPHICS_OFFSET + suspensions.ini independently of KN5 WHEEL_LF height,
    # while RR3's Silvia S15 physics compresses suspension ~3.0cm upward on track. Automatically skips open-wheel
    # F1 / Formula / Kart / Motorcycles (which have no painted fender arch directly over the outer wheel edge).
    body_lift_y = 0.0
    is_closed_fender_car = False
    _ext_pts_list = [sm.positions for sm in buckets["ext"] if len(sm.positions) >= 3]
    if _ext_pts_list and float(bmax[0] - bmin[0]) >= 1.10:
        _bp_ext = np.vstack(_ext_pts_list)
        _v_clears: list[float] = []
        _w_new = [list(pt_w_fl), list(pt_w_bl)]
        for _wi, _wp in enumerate(_w_new):
            _arch_band = _bp_ext[
                (np.abs(_bp_ext[:, 2] - _wp[2]) < 0.24)
                & (_bp_ext[:, 1] > _wp[1] + eff_wheel_r * 0.52)
                & (_bp_ext[:, 1] < _wp[1] + eff_wheel_r + 0.38)
                & (_bp_ext[:, 0] < _wp[0] + 0.22)
                & (_bp_ext[:, 0] > _wp[0] - 0.22)
            ]
            if len(_arch_band) >= 15:
                is_closed_fender_car = True
                _fender_ox = float(np.percentile(_arch_band[:, 0], 4))  # outer left painted fender lip (negative X)
                # Lateral flush fitment: tuck outer tyre face cleanly 1.5cm inside painted fender lip (Stock S15 = -1.8cm!)
                # Tolerance 0.22m catches wide-offset mods like mercedes-benz_w140 (+13.6cm poke) & ncr_s30z (+2.1cm)!
                if _wp[0] < _fender_ox + 0.013:
                    _tuck_to = min(-0.55, _fender_ox + 0.016)
                    if abs(_tuck_to - _wp[0]) <= 0.22:
                        _wp[0] = _tuck_to
                # Measure vertical fender arch lip clearance directly above tyre crown
                _lip_top = _arch_band[
                    (np.abs(_arch_band[:, 2] - _wp[2]) < 0.14)
                    & (_arch_band[:, 0] <= _fender_ox + 0.09)
                ]
                if len(_lip_top) >= 6:
                    _arch_y = float(np.percentile(_lip_top[:, 1], 5))
                    _v_clears.append(_arch_y - (_wp[1] + eff_wheel_r))
        pt_w_fl = (float(_w_new[0][0]), float(_w_new[0][1]), float(_w_new[0][2]))
        pt_w_bl = (float(_w_new[1][0]), float(_w_new[1][1]), float(_w_new[1][2]))
        pt_w_fr = (-pt_w_fl[0], pt_w_fl[1], pt_w_fl[2])
        pt_w_br = (-pt_w_bl[0], pt_w_bl[1], pt_w_bl[2])

        if _v_clears:
            _worst_vc = min(_v_clears)
            # Target >= +4.6cm static clearance (matches Stock S15's +3.9cm above 2*R, leaving ~1.5cm clean gap after
            # RR3's ~3.0cm runtime suspension compression so tyres NEVER clip upward into silver/painted fenders!)
            if _worst_vc < 0.044:
                body_lift_y = float(np.clip(0.046 - _worst_vc, 0.0, 0.22))
                for _bk_l in ("ext", "misc", "lights", "windows", "interior", "mirror_glass", "steering_wheel"):
                    for _sm_l in buckets[_bk_l]:
                        if len(_sm_l.positions):
                            _sm_l.positions = _sm_l.positions.copy()
                            _sm_l.positions[:, 1] += np.float32(body_lift_y)
                for _dk in list(dummies_rr3.keys()):
                    if not _dk.upper().startswith(("WHEEL_", "HUB_", "SUSP_", "DISC_")):
                        dummies_rr3[_dk] = dummies_rr3[_dk] + np.array([0.0, body_lift_y, 0.0])
                bmin = bmin.copy()
                bmax = bmax.copy()
                bmin[1] += np.float32(body_lift_y)
                bmax[1] += np.float32(body_lift_y)
                log(
                    f"[AC->RR3 Car] Wheel-arch clearance guard: lifted body +{body_lift_y * 100:.1f}cm "
                    f"(static arch gap {_worst_vc * 100:+.1f}cm -> {(_worst_vc + body_lift_y) * 100:+.1f}cm)"
                )

    # Cap bloated tyre mesh widths (e.g. bmw_135i 37.3cm mesh vs 24.5cm tyres.ini!) on closed-fender cars
    _max_tyre_w = 0.42
    if is_closed_fender_car:
        _max_tyre_w = min(0.36, max(0.22, _tyres_ini_w * 1.12)) if _tyres_ini_w is not None else 0.35
    w_scale_x = float(np.clip(_max_tyre_w / max(raw_fl_width, 0.14), 0.62, 1.0)) if raw_fl_width > _max_tyre_w else 1.0
    fl_width = max(0.14, min(0.42, raw_fl_width * w_scale_x))

    def normalize_wheel_submeshes(sms: list[SubMeshData]) -> list[SubMeshData]:
        out: list[SubMeshData] = []
        for sm in sms:
            p = sm.positions.copy()
            p[:, 0] = (p[:, 0] - fl_outer_x) * np.float32(w_scale_x)
            p[:, 1] = (p[:, 1] - fl_cy) * w_scale_yz
            p[:, 2] = (p[:, 2] - fl_cz) * w_scale_yz
            out.append(SubMeshData(p, sm.normals.copy(), sm.uvs.copy(), sm.indices.copy(), sm.tex_key, sm.name))
        return out

    norm_rim = normalize_wheel_submeshes(buckets["wheel_fl_rim"])
    norm_tyre = normalize_wheel_submeshes(buckets["wheel_fl_tyre"])
    norm_rotor = normalize_wheel_submeshes(buckets["wheel_fl_rotor"])
    norm_caliper = normalize_wheel_submeshes(buckets["caliper_fl"])

    log(f"[AC->RR3 Car] Packing texture atlases & optimizing meshes (max_tex={max_tex_dim})...")
    ext_p, ext_n, ext_uv, ext_i, ext_atlas = pack_bucket_and_atlas(
        buckets["ext"], mat_images, atlas_size=max_tex_dim, max_verts=200000, fallback_rgba=(200, 40, 40, 255)
    )
    # Include mirror glass in exterior misc_p so side/rearview mirrors look solid reflective glass in chase/showroom cams!
    misc_p, misc_n, misc_uv, misc_i, misc_atlas = pack_bucket_and_atlas(
        buckets["misc"] + buckets["mirror_glass"], mat_images, atlas_size=min(1024, max_tex_dim), max_verts=90000, fallback_rgba=(38, 40, 44, 255)
    )
    light_p, light_n, light_uv, light_i, light_atlas = pack_bucket_and_atlas(
        buckets["lights"], mat_images, atlas_size=min(512, max_tex_dim), max_verts=45000, fallback_rgba=(220, 45, 45, 255)
    )

    # Extract real brake-light & headlight submeshes for RR3 active braking glow + exact light .points!
    brake_sms = [
        sm for sm in buckets["lights"]
        if sm.is_rear_brake or (len(sm.positions) > 0 and float(sm.positions[:, 2].mean()) > float(bmax[2]) * 0.56)
    ]
    headlight_sms = [
        sm for sm in buckets["lights"]
        if not sm.is_rear_brake and len(sm.positions) > 0 and float(sm.positions[:, 2].mean()) < float(bmin[2]) * 0.50
    ]
    brk_lit_draw = ImageDraw.Draw(light_atlas)
    lw_a, lh_a = light_atlas.size
    brk_lit_draw.rectangle([lw_a - 16, lh_a - 16, lw_a, lh_a], fill=(255, 28, 22))
    brk_uv_pt = np.array([1.0 - 8.0 / lw_a, 1.0 - 8.0 / lh_a], dtype=np.float32)

    def _collect_brake_side(side: str) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
        bp_l, bn_l, bi_l = [], [], []
        voff = 0
        for sm in brake_sms:
            tris = sm.indices.reshape(-1, 3)
            xc = sm.positions[tris, 0].mean(axis=1)
            zc = sm.positions[tris, 2].mean(axis=1)
            rear_ok = zc > float(bmax[2]) * 0.45
            if side == "left":
                m = rear_ok & (xc < -0.18)
            elif side == "right":
                m = rear_ok & (xc > 0.18)
            else:
                m = rear_ok & (xc >= -0.18) & (xc <= 0.18)
            if not np.any(m):
                continue
            st = tris[m]
            u, inv = np.unique(st, return_inverse=True)
            p_out = sm.positions[u].copy()
            p_out[:, 2] += 0.004
            bp_l.append(p_out)
            bn_l.append(sm.normals[u])
            bi_l.append(inv.astype(np.uint32) + voff)
            voff += len(u)
        if not bp_l:
            return (
                np.zeros((0, 3), dtype=np.float32),
                np.zeros((0, 3), dtype=np.float32),
                np.zeros((0, 2), dtype=np.float32),
                np.zeros(0, dtype=np.uint32),
            )
        pp = np.vstack(bp_l)
        nn = np.vstack(bn_l)
        ii = np.concatenate(bi_l)
        uu = np.tile(brk_uv_pt[None, :], (len(pp), 1))
        if len(pp) > 8000:
            pp, nn, uu, ii = cluster_decimate_mesh(pp, nn, uu, ii, max_verts=8000)
        return pp, nn, uu, ii

    brk_l_p, brk_l_n, brk_l_uv, brk_l_i = _collect_brake_side("left")
    brk_r_p, brk_r_n, brk_r_uv, brk_r_i = _collect_brake_side("right")
    brk_c_p, brk_c_n, brk_c_uv, brk_c_i = _collect_brake_side("center")

    # Universal safety fallback: if an AC car has no rear light geometry tagged, synthesize subtle
    # rear left/right LED brake-light strips flush with the rear deck so braking ALWAYS lights up!
    if len(brk_l_p) == 0 and len(brk_r_p) == 0 and len(brk_c_p) == 0:
        rz_fb = float(bmax[2]) - 0.02
        ry_fb = max(0.32, min(float(bmax[1]) * 0.62, float(bmax[1]) - 0.18))
        rx_fb = max(0.28, 0.5 * float(bmax[0] - bmin[0]) * 0.68)
        brk_l_p, brk_l_n, _, brk_l_i = _make_glow_quad((-rx_fb, ry_fb, rz_fb), 0.14, 0.045, facing_z=1.0)
        brk_l_uv = np.tile(brk_uv_pt[None, :], (len(brk_l_p), 1))
        brk_r_p, brk_r_n, _, brk_r_i = _make_glow_quad((rx_fb, ry_fb, rz_fb), 0.14, 0.045, facing_z=1.0)
        brk_r_uv = np.tile(brk_uv_pt[None, :], (len(brk_r_p), 1))

    win_p, win_n, win_uv, win_i, _win_atlas = pack_bucket_and_atlas(
        buckets["windows"], mat_images, atlas_size=256, max_verts=28000, fallback_rgba=(24, 30, 38, 180)
    )
    # Parse AC DRIVEREYES early so both Cockpit Cam sightline calibration & POINT_DRIVER share one source of truth!
    car_h = max(float(bmax[1]), 1.05)
    car_half_w = max(abs(float(bmin[0])), abs(float(bmax[0])), 0.85)
    car_ini = ac_kn5.parse_ac_ini(data_ini.get("car.ini", ""))
    drv_raw = car_ini.get("GRAPHICS", {}).get("DRIVEREYES", "")
    eye_rr3: np.ndarray | None = None
    if drv_raw and len(drv_raw.split(",")) >= 3:
        try:
            dx_e, dy_e, dz_e = [float(v.strip()) for v in drv_raw.split(",")[:3]]
            ey = dy_e - y_ground + body_lift_y
            if 0.45 <= ey <= car_h + 0.25 and abs(dx_e) <= car_half_w:
                eye_rr3 = np.array([-dx_e, ey, -dz_e], dtype=np.float64)
        except ValueError:
            pass

    # Systemic Steering-Wheel Sanitizer:
    # 1. Move detached stray submeshes (e.g. floor gearshift levers, kart tie-rods, headlights) out of steering_wheel.
    # 2. Split welded fixed steering-column shafts (>21cm ahead of rim) & low shrouds (>22cm below rim) cleanly into
    #    stationary buckets["interior"] so long columns never spin off-axis with the rim.
    # 3. Snap sw_pivot XY to the exact outer-30% rim-circle center (2 iterations -> <0.5cm wobble across all 242 cars!)
    #    and clamp sw_pivot Z within +-3.0cm of the rim plane so RR3's 25-deg tilt never lifts/drops the wheel!
    if buckets["steering_wheel"]:
        _sw_all_raw = np.vstack([sm.positions for sm in buckets["steering_wheel"] if len(sm.positions) >= 3])
        _rim_seed: np.ndarray | None = None
        if "STEER_HR" in dummies_rr3:
            _sh_d = dummies_rr3["STEER_HR"].copy()
            for _sm_s in buckets["steering_wheel"]:
                if len(_sm_s.positions) < 3:
                    continue
                _sp0, _sp1 = _sm_s.positions.min(axis=0), _sm_s.positions.max(axis=0)
                _sp_span = _sp1 - _sp0
                if max(float(_sp_span[0]), float(_sp_span[1])) >= 0.12:
                    _clamped_d = np.minimum(np.maximum(_sh_d, _sp0), _sp1)
                    if float(np.linalg.norm(_sh_d - _clamped_d)) <= 0.24:
                        _rim_seed = _sh_d
                        break
        if _rim_seed is None:
            _best_sm = None
            _best_score = -1.0
            for _sm_s in buckets["steering_wheel"]:
                if len(_sm_s.positions) < 3:
                    continue
                _sp0, _sp1 = _sm_s.positions.min(axis=0), _sm_s.positions.max(axis=0)
                _dx_s, _dy_s, _dz_s = float(_sp1[0] - _sp0[0]), float(_sp1[1] - _sp0[1]), float(_sp1[2] - _sp0[2])
                if 0.12 <= max(_dx_s, _dy_s) <= 0.56:
                    _sc = float(len(_sm_s.positions)) * (1.5 if _dz_s <= 0.35 else 0.7)
                    if _sc > _best_score:
                        _best_score = _sc
                        _best_sm = _sm_s
            if _best_sm is not None:
                _bp_s = _best_sm.positions
                _bz90 = float(np.percentile(_bp_s[:, 2], 90))
                _near_b = _bp_s[_bp_s[:, 2] >= _bz90 - 0.25]
                _use_b = _near_b if len(_near_b) >= 3 else _bp_s
                _rim_seed = (0.5 * (_use_b.min(axis=0) + _use_b.max(axis=0))).astype(np.float64)
            elif len(_sw_all_raw) >= 3:
                _rim_seed = (0.5 * (_sw_all_raw.min(axis=0) + _sw_all_raw.max(axis=0))).astype(np.float64)

        if _rim_seed is not None:
            # Step 1: Move detached outlier submeshes (>22cm closest distance from rim_seed) to interior/lights
            _kept_sw1: list[SubMeshData] = []
            _moved_sw_out: list[SubMeshData] = []
            if len(buckets["steering_wheel"]) > 1:
                for _sm_s in buckets["steering_wheel"]:
                    if len(_sm_s.positions) < 3:
                        continue
                    _dists = np.linalg.norm(_sm_s.positions.astype(np.float64) - _rim_seed[None, :], axis=1)
                    _d_min = float(_dists.min())
                    _ctr_s = 0.5 * (_sm_s.positions.min(axis=0) + _sm_s.positions.max(axis=0))
                    _d_ctr = float(np.linalg.norm(_ctr_s.astype(np.float64) - _rim_seed))
                    _sn_l = _sm_s.name.lower()
                    _sm_z0, _sm_z1 = float(_sm_s.positions[:, 2].min()), float(_sm_s.positions[:, 2].max())
                    _is_fixed_col = (
                        any(k in _sn_l for k in ("column", "cloumn", "tube_wheel"))
                        and (
                            (_sm_z1 - _sm_z0) > 0.24
                            or _sm_z0 < float(_rim_seed[2]) - 0.22
                            or _d_min > 0.14
                            or "tube_wheel" in _sn_l
                        )
                    )
                    if _d_min > 0.22 or _d_ctr > 0.36 or _is_fixed_col:
                        _moved_sw_out.append(_sm_s)
                    else:
                        _kept_sw1.append(_sm_s)
            else:
                _kept_sw1 = list(buckets["steering_wheel"])
            if _kept_sw1 and _moved_sw_out:
                buckets["steering_wheel"] = _kept_sw1
                for _ms in _moved_sw_out:
                    if any(k in f"{_ms.name} {_ms.mat_name}".lower() for k in ("light", "lamp")):
                        buckets["lights"].append(_ms)
                    else:
                        buckets["interior"].append(_ms)

            # Step 2: Split welded long fixed steering shafts & low column shrouds cleanly into buckets["interior"]
            _sw_pts2 = np.vstack([sm.positions for sm in buckets["steering_wheel"] if len(sm.positions) >= 3])
            if len(_sw_pts2) >= 6:
                _rim_z_ref = float(np.percentile(_sw_pts2[:, 2], 92))
                _rim_face_m = _sw_pts2[:, 2] >= (_rim_z_ref - 0.18)
                _rim_face = _sw_pts2[_rim_face_m] if int(_rim_face_m.sum()) >= 6 else _sw_pts2
                _rim_x_ref = 0.5 * (float(np.percentile(_rim_face[:, 0], 2)) + float(np.percentile(_rim_face[:, 0], 98)))
                _rim_y_ref = 0.5 * (float(np.percentile(_rim_face[:, 1], 2)) + float(np.percentile(_rim_face[:, 1], 98)))
                _rim_diam_est = max(
                    float(np.percentile(_rim_face[:, 0], 98) - np.percentile(_rim_face[:, 0], 2)),
                    float(np.percentile(_rim_face[:, 1], 98) - np.percentile(_rim_face[:, 1], 2)),
                )
                _xy_half_cap = max(0.22, min(0.30, _rim_diam_est * 0.58 + 0.03))
                _z_fwd_cut = _rim_z_ref - 0.21
                _z_bwd_cut = _rim_z_ref + 0.13
                _y_lo_cut = _rim_y_ref - _xy_half_cap
                _y_hi_cut = _rim_y_ref + _xy_half_cap + 0.04
                _kept_sw2: list[SubMeshData] = []
                _split_shaft_int: list[SubMeshData] = []
                for _sm_s in buckets["steering_wheel"]:
                    if len(_sm_s.indices) < 3 or len(_sm_s.positions) < 3:
                        continue
                    _sp0, _sp1 = _sm_s.positions.min(axis=0), _sm_s.positions.max(axis=0)
                    _needs_split = (
                        float(_sp0[2]) < _z_fwd_cut - 0.01
                        or float(_sp1[2]) > _z_bwd_cut + 0.01
                        or float(_sp0[1]) < _y_lo_cut - 0.01
                        or float(_sp1[1]) > _y_hi_cut + 0.01
                        or abs(float(_sp0[0]) - _rim_x_ref) > _xy_half_cap + 0.03
                        or abs(float(_sp1[0]) - _rim_x_ref) > _xy_half_cap + 0.03
                    )
                    if not _needs_split:
                        _kept_sw2.append(_sm_s)
                        continue
                    _ts = _sm_s.indices.reshape(-1, 3)
                    _xc_s = _sm_s.positions[_ts, 0].mean(axis=1)
                    _yc_s = _sm_s.positions[_ts, 1].mean(axis=1)
                    _zc_s = _sm_s.positions[_ts, 2].mean(axis=1)
                    _zmin_s = _sm_s.positions[_ts, 2].min(axis=1)
                    _km = (
                        (_zc_s >= _z_fwd_cut)
                        & (_zmin_s >= _rim_z_ref - 0.25)
                        & (_zc_s <= _z_bwd_cut)
                        & (_yc_s >= _y_lo_cut)
                        & (_yc_s <= _y_hi_cut)
                        & (np.abs(_xc_s - _rim_x_ref) <= _xy_half_cap + 0.02)
                    )
                    if np.all(_km):
                        _kept_sw2.append(_sm_s)
                    else:
                        if np.any(_km):
                            _u_k, _inv_k = np.unique(_ts[_km], return_inverse=True)
                            _kept_sw2.append(
                                SubMeshData(
                                    _sm_s.positions[_u_k], _sm_s.normals[_u_k], _sm_s.uvs[_u_k],
                                    _inv_k.ravel().astype(np.uint32), _sm_s.tex_key, _sm_s.name,
                                    is_rear_brake=_sm_s.is_rear_brake, is_priority_tex=_sm_s.is_priority_tex,
                                    mat_name=_sm_s.mat_name, is_alpha=_sm_s.is_alpha, pbr_uv1=_sm_s.pbr_uv1,
                                )
                            )
                        if np.any(~_km):
                            _u_o, _inv_o = np.unique(_ts[~_km], return_inverse=True)
                            _split_shaft_int.append(
                                SubMeshData(
                                    _sm_s.positions[_u_o], _sm_s.normals[_u_o], _sm_s.uvs[_u_o],
                                    _inv_o.ravel().astype(np.uint32), _sm_s.tex_key, _sm_s.name + "_col",
                                    is_rear_brake=_sm_s.is_rear_brake, is_priority_tex=False,
                                    mat_name=_sm_s.mat_name, is_alpha=_sm_s.is_alpha, pbr_uv1=_sm_s.pbr_uv1,
                                )
                            )
                if _kept_sw2 and _split_shaft_int:
                    buckets["steering_wheel"] = _kept_sw2
                    buckets["interior"].extend(_split_shaft_int)

    sw_mesh_ctr: np.ndarray | None = None
    sw_all: np.ndarray | None = None
    if buckets["steering_wheel"]:
        sw_all = np.vstack([sm.positions for sm in buckets["steering_wheel"]])
        sw_mesh_ctr = (0.5 * (sw_all.min(axis=0) + sw_all.max(axis=0))).astype(np.float64)

    if "STEER_HR" in dummies_rr3:
        sw_pivot = dummies_rr3["STEER_HR"].copy()
        # Guard against AC mods that leave STEER_HR dummy at origin/column base far from the wheel rim!
        if sw_mesh_ctr is not None and float(np.linalg.norm(sw_pivot - sw_mesh_ctr)) > 0.16:
            sw_pivot = sw_mesh_ctr.copy()
    elif sw_mesh_ctr is not None:
        sw_pivot = sw_mesh_ctr.copy()
    elif eye_rr3 is not None:
        sw_pivot = np.array([eye_rr3[0], max(0.55, eye_rr3[1] - 0.26), eye_rr3[2] - 0.46], dtype=np.float64)
    else:
        sw_pivot = np.array([-0.34, float(bmax[1]) * 0.62, -0.32], dtype=np.float64)

    # Precision Outer-30% Rim-Circle Pivot Centering (eliminates eccentric wobble & Z lever-arm tilt lift!)
    # Initialize XY at the sanitized steering-wheel bbox center before damped refinement so asymmetric
    # heavy lower spokes NEVER cause top/bottom arc oscillation!
    if sw_all is not None and len(sw_all) >= 6:
        _piv_c = sw_pivot.copy()
        _piv_c[0] = 0.5 * (float(sw_all[:, 0].min()) + float(sw_all[:, 0].max()))
        _piv_c[1] = 0.5 * (float(sw_all[:, 1].min()) + float(sw_all[:, 1].max()))
        for _it_sw in range(6):
            _dxy_sw = np.sqrt((sw_all[:, 0] - _piv_c[0]) ** 2 + (sw_all[:, 1] - _piv_c[1]) ** 2)
            _r70_sw = float(np.percentile(_dxy_sw, 70))
            _rm_sw = _dxy_sw >= _r70_sw
            _rp_sw = sw_all[_rm_sw] if int(_rm_sw.sum()) >= 6 else sw_all
            _rcx_sw = 0.5 * (float(_rp_sw[:, 0].min()) + float(_rp_sw[:, 0].max()))
            _rcy_sw = 0.5 * (float(_rp_sw[:, 1].min()) + float(_rp_sw[:, 1].max()))
            _rcz_sw = float(np.median(_rp_sw[:, 2]))
            _err_xy = math.hypot(_piv_c[0] - _rcx_sw, _piv_c[1] - _rcy_sw)
            if _err_xy > 0.002:
                _piv_c[0] = 0.5 * _piv_c[0] + 0.5 * _rcx_sw
                _piv_c[1] = 0.5 * _piv_c[1] + 0.5 * _rcy_sw
            if abs(_piv_c[2] - _rcz_sw) > 0.030:
                _piv_c[2] = float(np.clip(_piv_c[2], _rcz_sw - 0.028, _rcz_sw + 0.028))
            if _err_xy <= 0.002:
                break
        sw_pivot = _piv_c

    # Sanity-guard sw_pivot & eye_rr3 against corrupted engine-bay dummies/DRIVEREYES (e.g. mercedes_amg_e63_brabus_800
    # placing pt_driver.z = -1.507m in the front bumper!) while preserving buses/trucks whose cabin sits at the front!
    _car_z_span = float(bmax[2] - bmin[2])
    if (not is_long_vehicle) and _car_z_span > 2.5:
        _max_front_sw_z = float(bmin[2]) + max(0.90, _car_z_span * 0.22)
        if float(sw_pivot[2]) < _max_front_sw_z and sw_mesh_ctr is not None and float(sw_mesh_ctr[2]) >= _max_front_sw_z:
            sw_pivot = sw_mesh_ctr.copy()
        if eye_rr3 is not None and (float(eye_rr3[2]) < float(sw_pivot[2]) + 0.12 or float(eye_rr3[2]) < _max_front_sw_z):
            eye_rr3 = np.array([float(sw_pivot[0]), max(float(sw_pivot[1]) + 0.24, float(eye_rr3[1])), float(sw_pivot[2]) + 0.44], dtype=np.float64)

    if eye_rr3 is None:
        eye_rr3 = np.array([sw_pivot[0], sw_pivot[1] + 0.25, sw_pivot[2] + 0.46], dtype=np.float64)

    # Calibrate exterior window UVs to RR3's shared common/car_windows.etc.dds.z verified Mip-0 optical glass pixels!
    # Previously random AC window UVs landed on opaque black frit (alpha=255), orange rear defrosters (alpha=221),
    # and heavy privacy blocks (alpha=170). Mapping constant per-pane UVs keeps dUV/dx=0 (exact Mip-0 sampling):
    #   - Front windshield, side windows & clear headlight lenses: (0.106, 0.060) -> RGBA=(17,17,17,51)  [20% crystal clear!]
    #   - Panoramic glass roof & rear window:                      (0.100, 0.060) -> RGBA=(17,17,17,85)  [33% sleek OEM tint!]
    if len(win_p) > 0:
        is_roof_or_rear = (win_n[:, 1] > 0.56) | (win_p[:, 2] > float(sw_pivot[2]) + 0.58)
        win_uv = np.empty((len(win_p), 2), dtype=np.float32)
        win_uv[:, 0] = np.where(is_roof_or_rear, 0.100, 0.106).astype(np.float32)
        win_uv[:, 1] = 0.060

    # Empirically verified RR3 donor Silvia S15 Cockpit Camera mechanics (proven via live 1080p Eden A/B tests):
    # - Camera X & Y follow POINT_STEERING_WHEEL (at Y ≈ sw_y + 0.265m), while Camera Z is FIXED in car-origin
    #   space at Z_cam ≈ +0.296m (does NOT move with POINT_STEERING_WHEEL.z!).
    # - Previously, AC cars with forward wheels (e.g. Lynk & Co 03 sw_z=-0.371, BYD Han -0.424, SU7 Ultra -0.514)
    #   left the camera 0.67m..0.81m behind the steering wheel -> severe 0.5x fisheye ("雷霆大广角") exposing all
    #   3 pedals, rear door panels & shrunk windshield!
    # - Placing POINT_STEERING_WHEEL (in _int.points ONLY, zero exterior effect!) and _int_a.m3g at target_sw_z
    #   = 0.296 - desired_eye_dz (desired_eye_dz ∈ [0.40..0.46m]) puts EVERY AC car at authentic human driver eye
    #   distance with TRUE ~1.06x natural cabin proportions, ZERO fisheye, ZERO pedals, ZERO tilt lift!
    # CRITICAL: In RR3, POINT_DRIVER (in .points) anchors BOTH the exterior 3D driver helmet (at seat_y)
    # AND the Cockpit Camera eye position at (pt_driver.x, pt_driver.y + 0.280, pt_driver.z + 0.165)!
    # Computing pt_driver FIRST and anchoring _cockpit_xform relative to donor_cam_{y,z}_world derived from
    # pt_driver guarantees EVERY vehicle class — tall SUVs, sedans, low GT3s, LMH hypercars, AND center-seat
    # F1 single-seaters — gets identical Stock-S15-calibrated Cockpit FOV with ZERO low-camera or seat clipping!
    # ALWAYS align driver X to real 3D steering wheel X when a valid steering wheel sits inside the cabin!
    # Previously, a stale flipped LHD/RHD car.ini DRIVEREYES.x (e.g. hk51_p1_spec_nsx_na2 RHD wheel +0.44m vs
    # LHD DRIVEREYES -0.34m, or mercedes_amg_e63_brabus_800 +0.375m) bypassed the 0.18m check and caused
    # _cockpit_xform to translate the ENTIRE interior 0.78m sideways out of the chassis!
    if buckets["steering_wheel"] and abs(float(sw_pivot[0])) <= car_half_w * 0.82:
        drv_x_sync = float(sw_pivot[0])
    else:
        drv_x_sync = float(sw_pivot[0]) if abs(float(eye_rr3[0]) - float(sw_pivot[0])) <= 0.18 else float(eye_rr3[0])
    # Guard against extreme rearward DRIVEREYES (e.g. NCR_S30Z_Momento z=+0.71m, ks_maserati_250f z=+0.88m)
    # where placing POINT_DRIVER far behind sw_pivot buries the RR3 cockpit camera (+0.165m behind POINT_DRIVER)
    # inside rear pillars/seats or leaves the steering wheel behind the fixed camera frustum!
    drv_z_clamped = float(eye_rr3[2])
    if drv_z_clamped > float(sw_pivot[2]) + 0.44:
        drv_z_clamped = float(sw_pivot[2]) + 0.36
    # Motorcycle / ultra-narrow fairing guard (e.g. 2sloww_hayabusa): keep rider eye cleanly above windscreen/tank
    is_motorcycle = (float(bmax[0] - bmin[0]) < 0.90) and ("HUB_F" in dummies_rr3 or "HUB_R" in dummies_rr3)
    if is_motorcycle:
        seat_y = max(0.76, float(bmax[1]) - 0.24)
        drv_z_clamped = max(-0.10, min(0.15, float(sw_pivot[2]) + 0.34))
    else:
        seat_y = max(0.32, min(car_h - 0.46, float(eye_rr3[1]) - 0.38))
    pt_driver = (drv_x_sync, seat_y, drv_z_clamped)

    # Forward-raycast cockpit camera clearance guard against opaque exterior body/halo/headrest/B-pillar meshes!
    # Zero effect on all already-unobstructed cars; rescues F1/rally/classic cars whose exterior airbox/halo/pillar
    # sits inside the +0.165m rearward RR3 camera offset (e.g. gp_2026_r26, gp_2026_vf26, acfl_f1_2024_williams,
    # ncr_s30z_momento, livery_castrol_yaris_rally1)!
    _ext_tri_v0: list[np.ndarray] = []
    _ext_tri_v1: list[np.ndarray] = []
    _ext_tri_v2: list[np.ndarray] = []
    for _sm in buckets["ext"] + buckets["misc"]:
        if len(_sm.indices) >= 3 and len(_sm.positions) >= 3:
            _t = _sm.indices.reshape(-1, 3)
            _p = _sm.positions.astype(np.float32)
            _ext_tri_v0.append(_p[_t[:, 0]])
            _ext_tri_v1.append(_p[_t[:, 1]])
            _ext_tri_v2.append(_p[_t[:, 2]])
    if _ext_tri_v0:
        _tv0 = np.vstack(_ext_tri_v0)
        _tv1 = np.vstack(_ext_tri_v1)
        _tv2 = np.vstack(_ext_tri_v2)
        # Pre-filter triangles near the driver X/Y corridor for microsecond raycasts
        _tb_min = np.minimum(np.minimum(_tv0, _tv1), _tv2)
        _tb_max = np.maximum(np.maximum(_tv0, _tv1), _tv2)
        _keep_c = (
            (_tb_max[:, 0] >= drv_x_sync - 0.35)
            & (_tb_min[:, 0] <= drv_x_sync + 0.35)
            & (_tb_max[:, 1] >= seat_y + 0.05)
            & (_tb_min[:, 1] <= seat_y + 0.75)
        )
        _tv0, _tv1, _tv2 = _tv0[_keep_c], _tv1[_keep_c], _tv2[_keep_c]
        if len(_tv0) > 0:
            _e1 = _tv1 - _tv0
            _e2 = _tv2 - _tv0
            _rd = np.array([0.0, 0.0, -1.0], dtype=np.float32)  # RR3 forward is -Z
            _h_vec = np.cross(np.broadcast_to(_rd, _e2.shape), _e2)
            _a_det = np.sum(_e1 * _h_vec, axis=1)
            _valid_a = np.abs(_a_det) > 1e-6
            _inv_a = np.where(_valid_a, 1.0 / np.where(_valid_a, _a_det, 1.0), 0.0)

            def _min_fwd_hit(cx: float, cy: float, cz: float) -> float:
                best_t = 99.0
                for _ox, _oy in ((0.0, 0.0), (-0.04, 0.0), (0.04, 0.0), (0.0, 0.03), (0.0, -0.02)):
                    _ro = np.array([cx + _ox, cy + _oy, cz], dtype=np.float32)
                    _s = _ro - _tv0
                    _u = _inv_a * np.sum(_s * _h_vec, axis=1)
                    _m = _valid_a & (_u >= 0.0) & (_u <= 1.0)
                    if not np.any(_m):
                        continue
                    _q = np.cross(_s[_m], _e1[_m])
                    _v = _inv_a[_m] * np.sum(_rd * _q, axis=1)
                    _m2 = (_v >= 0.0) & (_u[_m] + _v <= 1.0)
                    if not np.any(_m2):
                        continue
                    _t_hit = _inv_a[_m][_m2] * np.sum(_e2[_m][_m2] * _q[_m2], axis=1)
                    _pos_t = _t_hit[(_t_hit > 0.005) & (_t_hit < 2.0)]
                    if len(_pos_t):
                        best_t = min(best_t, float(_pos_t.min()))
                return best_t

            _cam_y0 = float(pt_driver[1]) + 0.280
            _cam_z0 = float(pt_driver[2]) + 0.165
            _h0 = _min_fwd_hit(drv_x_sync, _cam_y0, _cam_z0)
            if _h0 < 0.42:
                best_cand = (_h0, pt_driver[1], pt_driver[2])
                for _dy_try in (0.0, 0.04, 0.08, 0.12, 0.16, -0.04, -0.08):
                    for _dz_try in (0.0, -0.06, -0.12, -0.18, -0.24, -0.30):
                        _ny = pt_driver[1] + _dy_try
                        _nz = pt_driver[2] + _dz_try
                        if _ny < 0.28 or (_ny + 0.280) > car_h + 0.15:
                            continue
                        # Keep camera strictly behind steering wheel by >= 0.16m
                        if (_nz + 0.165) < float(sw_pivot[2]) + 0.16:
                            continue
                        _ht = _min_fwd_hit(drv_x_sync, _ny + 0.280, _nz + 0.165)
                        if _ht > best_cand[0] + 0.02:
                            best_cand = (_ht, _ny, _nz)
                        if _ht >= 0.58:
                            best_cand = (_ht, _ny, _nz)
                            break
                    if best_cand[0] >= 0.58:
                        break
                if best_cand[0] > _h0 + 0.05:
                    log(
                        f"[AC->RR3 Car] Cleared cockpit camera obstruction ({_h0:.2f}m -> {best_cand[0]:.2f}m): "
                        f"pt_driver y={pt_driver[1]:.3f}->{best_cand[1]:.3f}, z={pt_driver[2]:.3f}->{best_cand[2]:.3f}"
                    )
                    pt_driver = (drv_x_sync, float(best_cand[1]), float(best_cand[2]))

    donor_cam_dy = 0.265
    donor_cam_y_world = float(pt_driver[1]) + 0.280
    donor_cam_z_world = float(pt_driver[2]) + 0.165

    # Measure actual steering wheel rim top, dashboard top, TRUE local cabin roof (excluding rear wings/shark-fins!),
    # and open-cockpit/open-wheel detection directly from grounded 3D AC geometry!
    int_all_pts = np.vstack([sm.positions for sm in buckets["interior"] if len(sm.positions)]) if buckets["interior"] else np.zeros((0, 3), dtype=np.float32)
    ext_all_pts = np.vstack([sm.positions for sm in buckets["ext"] if len(sm.positions)]) if buckets["ext"] else np.zeros((0, 3), dtype=np.float32)
    win_all_pts = np.vstack([sm.positions for sm in buckets["windows"] if len(sm.positions)]) if buckets["windows"] else np.zeros((0, 3), dtype=np.float32)
    sw_top_rel = 0.165
    if buckets["steering_wheel"]:
        sw_y_all = np.concatenate([sm.positions[:, 1] for sm in buckets["steering_wheel"] if len(sm.positions)])
        if len(sw_y_all):
            sw_top_rel = float(np.clip(float(np.percentile(sw_y_all, 99)) - float(sw_pivot[1]), 0.12, 0.22))
    dash_top_rel = 0.14
    if len(int_all_pts) >= 16:
        dm = (
            (int_all_pts[:, 2] < float(sw_pivot[2]) - 0.04)
            & (int_all_pts[:, 2] > float(sw_pivot[2]) - 0.65)
            & (np.abs(int_all_pts[:, 0] - float(sw_pivot[0])) < 0.45)
            & (int_all_pts[:, 1] > float(sw_pivot[1]) - 0.05)
            & (int_all_pts[:, 1] < float(sw_pivot[1]) + 0.24)
        )
        if np.any(dm):
            dash_top_rel = float(np.percentile(int_all_pts[dm, 1], 95)) - float(sw_pivot[1])

    roof_pts_c = (
        np.vstack([p for p in (int_all_pts, ext_all_pts, win_all_pts) if len(p) > 0])
        if (len(int_all_pts) or len(ext_all_pts) or len(win_all_pts))
        else np.zeros((0, 3), dtype=np.float32)
    )
    # Detect open-cockpit / open-wheel cars (F1, Formula, Kart, Can-Am): no wide windshield/roof header above eye ahead of driver!
    is_open_cockpit = False
    if len(roof_pts_c) >= 16:
        ahead_over_eye = roof_pts_c[
            (roof_pts_c[:, 2] > float(sw_pivot[2]) - 0.55)
            & (roof_pts_c[:, 2] < float(eye_rr3[2]) + 0.05)
            & (np.abs(roof_pts_c[:, 0] - float(sw_pivot[0])) < 0.45)
            & (roof_pts_c[:, 1] > float(eye_rr3[1]) + 0.07)
        ]
        # Exclude narrow F1 halo center strut by requiring span_x >= 0.34m and >= 20 vertices overhead ahead of eye
        ahead_x_span = float(ahead_over_eye[:, 0].max() - ahead_over_eye[:, 0].min()) if len(ahead_over_eye) >= 2 else 0.0
        if len(ahead_over_eye) < 20 or ahead_x_span < 0.34:
            is_open_cockpit = True

    # Measure TRUE local cabin roof height strictly above driver cockpit [sw_z - 0.15 .. eye_z + 0.35]
    # (NEVER corrupted by tall GT3 rear wings, LMH shark-fins, or roof antennas!)
    cabin_roof_y = float(bmax[1]) - 0.06
    if len(roof_pts_c) >= 16:
        local_cab = roof_pts_c[
            (np.abs(roof_pts_c[:, 0] - float(sw_pivot[0])) < 0.36)
            & (roof_pts_c[:, 2] > float(sw_pivot[2]) - 0.15)
            & (roof_pts_c[:, 2] < float(eye_rr3[2]) + 0.35)
        ]
        if len(local_cab) >= 16:
            cabin_roof_y = float(np.percentile(local_cab[:, 1], 97))
    roof_rel = max(0.32, cabin_roof_y - float(sw_pivot[1]))

    ac_eye_dy = float(eye_rr3[1] - sw_pivot[1])
    ac_eye_dz = float(eye_rr3[2] - sw_pivot[2])
    # Adaptive Stock-S15 Cockpit Camera calibration:
    # - Tall sedans/EVs (cabin_roof_y - sw_y >= 0.48m, ac_eye_dy ~ 0.25..0.28m) stay 100% locked to our
    #   Stock-S15 calibration (s_cockpit=1.12, eye_above_sw=0.26m) with zero regression on Chinese sedans!
    # - Ultra-low LMH/LMDh/GT3/Supercars/F1 (cabin_roof_y - sw_y ~ 0.36..0.45m, ac_eye_dy ~ 0.16..0.21m)
    #   adapt smoothly (s_cockpit=1.04..1.10, eye_above_sw=0.175..0.22m, desired_eye_dz up to 0.355m)
    #   so the camera NEVER punches through tight prototype/supercar roofs or rams into sloped A-pillars!
    cabin_head_span = cabin_roof_y - float(sw_pivot[1])
    # Calibrate donor_cam_z_world against RR3 donor Silvia S15's real cockpit camera lens (Z_cam_real ≈ pt_driver[2] + 0.56m):
    # - Open-cockpit F1 / Formula cars previously sat ~0.68m behind the small F1 wheel with s_cockpit=1.04, producing
    #   extreme wide-angle fisheye ("广角太大了") with a huge bowed Halo & long tub tunnel. Advancing donor_cam_z_world
    #   to pt_driver[2] + 0.405 with s_cockpit=1.16 brings the driver eye naturally inside the Halo (~0.45m to wheel)!
    # - Closed-cabin GT3/LMH/sedans advance gently to pt_driver[2] + 0.245 with s_cockpit in [1.09..1.12] for crisp,
    #   non-fisheye Stock-S15 framing with zero pedal/footwell exposure.
    if is_open_cockpit:
        # Advance driver eye inside the Halo (~0.48m to wheel) with s_cockpit=1.14 so BOTH side mirrors
        # remain cleanly visible inside left/right edges while eliminating distant wide-angle fisheye!
        donor_cam_z_world = float(pt_driver[2]) + 0.355
        s_cockpit = 1.14
        desired_eye_dz = float(np.clip(ac_eye_dz * 0.68, 0.275, 0.315)) if 0.28 < ac_eye_dz < 0.85 else 0.285
    elif cabin_head_span >= 0.48:
        # Closed-cabin Stock-S15 framing: donor_cam_z_world = pt_driver[2] + 0.195 with desired_eye_dz in
        # [0.295..0.340] places (pt_driver.z + 0.165) - sw_z cleanly at ~0.275..0.310m (inside Stock S15
        # [0.255..0.325] anti-fisheye band, eliminating zNear clipping & M4 GT3 rollcage top drop!).
        donor_cam_z_world = float(pt_driver[2]) + 0.195
        s_cockpit = 1.11
        desired_eye_dz = float(np.clip(ac_eye_dz * 0.70, 0.295, 0.340)) if 0.28 < ac_eye_dz < 0.85 else 0.310
    else:
        donor_cam_z_world = float(pt_driver[2]) + 0.195
        s_cockpit = float(np.clip(1.08 + (cabin_head_span - 0.38) * 0.30, 1.08, 1.11))
        desired_eye_dz = float(np.clip(ac_eye_dz * 0.70, 0.295, 0.340)) if 0.28 < ac_eye_dz < 0.85 else 0.310
    target_sw_z = donor_cam_z_world - desired_eye_dz

    if is_open_cockpit:
        # Keep open-cockpit Halo hoop cleanly along the upper visor edge (instead of cutting across mid-sky)
        # while placing the steering wheel boldly at the lower-center with zero empty footwell tunnel below!
        eye_above_sw = float(np.clip(ac_eye_dy - 0.040, 0.135, 0.205)) if 0.12 <= ac_eye_dy <= 0.34 else 0.175
    else:
        # Maintain generous sightline above steering wheel rim (preventing Purosangue SW-to-cluster overlap)
        _min_eye_dy = 0.215 if cabin_head_span >= 0.45 else 0.180
        eye_above_sw = float(np.clip(ac_eye_dy, _min_eye_dy, 0.260)) if 0.12 <= ac_eye_dy <= 0.34 else 0.255
    target_sw_y = donor_cam_y_world - eye_above_sw
    # Gentle downward cowl trim ONLY if dashboard top exceeds comfortable eye-to-dash clearance.
    # CRITICAL ERGONOMICS FIX: Apply cockpit_shift_y to BOTH sw_anchor_world AND the dashboard together
    # (never dropping ONLY the dashboard -4.5cm behind a stationary steering wheel hub, which buried
    # live clusters behind the SW hub & spokes on Purosangue, Bentley, and AMG!).
    dash_y_est = target_sw_y + dash_top_rel * s_cockpit
    want_drop = 0.0 if is_open_cockpit else max(0.0, dash_y_est - (donor_cam_y_world - 0.135))
    max_drop_roof = 0.048 if is_open_cockpit else max(0.0, (target_sw_y + roof_rel * s_cockpit) - (donor_cam_y_world + 0.145))
    cockpit_shift_y = -float(np.clip(want_drop, 0.0, min(max_drop_roof, 0.045)))
    # Guard generous roof/rollcage headroom (>= 0.145m below cabin_roof_y) on tight GT3/LMH/Supercar roofs!
    if not is_open_cockpit:
        roof_y_final = target_sw_y + roof_rel * s_cockpit + cockpit_shift_y
        if roof_y_final < donor_cam_y_world + 0.145:
            target_sw_y = min(donor_cam_y_world - 0.165, target_sw_y + (donor_cam_y_world + 0.145 - roof_y_final))
    # Move steering wheel down in lockstep with cockpit_shift_y (within Stock S15 eye_dy <= 0.266m bound!)
    if not is_open_cockpit and cockpit_shift_y < 0.0:
        _sw_y_min_ok = donor_cam_y_world - 0.266
        _sw_drop = max(cockpit_shift_y, _sw_y_min_ok - target_sw_y)
        _sw_drop = min(0.0, _sw_drop)
        target_sw_y += _sw_drop
        cockpit_shift_y -= _sw_drop
    # Zero static Z offset relative to sw_anchor_world (steering wheel sits 100% flush on dashboard column stalk!)
    cockpit_shift_z = 0.0
    # Subtle nose-down cowl opening (0.6..1.5 deg) on closed cabins keeps horizon wide open WITHOUT pitching
    # instrument clusters 35cm ahead down behind the steering wheel hub!
    dash_clear_eff = donor_cam_y_world - (target_sw_y + dash_top_rel * s_cockpit + cockpit_shift_y)
    need_extra_drop = max(0.0, 0.155 - dash_clear_eff)
    pitch_open_deg = 0.0 if is_open_cockpit else float(np.clip(0.6 + math.degrees(math.atan2(need_extra_drop, 0.65)), 0.6, 1.5))
    pitch_open_rad = math.radians(pitch_open_deg)
    cos_p, sin_p = math.cos(pitch_open_rad), math.sin(pitch_open_rad)
    # Stock-S15-matched steering wheel radius (0.158m capped <=0.98x on closed cabins so oversized hubs/spokes
    # never rise up and clip the lower live instrument cluster, e.g. Ferrari Purosangue!)
    s_sw_cockpit = float(np.clip(0.158 / max(sw_top_rel, 0.12), 0.88, 0.98 if not is_open_cockpit else 1.08))
    sw_anchor_world = np.array([drv_x_sync, target_sw_y, target_sw_z], dtype=np.float32)

    def _cockpit_xform(pts: np.ndarray) -> np.ndarray:
        if len(pts) == 0:
            return pts.copy()
        piv = sw_pivot.astype(np.float32)
        d = (pts - piv) * np.float32(s_cockpit)
        out = d.copy()
        out[:, 1] = d[:, 1] * np.float32(cos_p) + d[:, 2] * np.float32(sin_p) + np.float32(cockpit_shift_y)
        out[:, 2] = -d[:, 1] * np.float32(sin_p) + d[:, 2] * np.float32(cos_p) + np.float32(cockpit_shift_z)
        return out + sw_anchor_world

    # UV-panel-fitted blank screen composition: for any blank black screen texture (e.g. SU7 Max 1AMo.dds,
    # Trumpchi Empow Dash_Mon.dds), measure the exact wrapped UV sub-rectangles of its driver cluster &
    # center infotainment panels and paint dedicated uncropped OEM UIs directly into each panel's UV rect!
    if blank_screen_tkeys:
        for btkey in blank_screen_tkeys:
            b_sms = [sm for sm in buckets["interior"] if sm.tex_key == btkey]
            if b_sms:
                composed_im = _compose_blank_screen_for_uv_panels(
                    b_sms, sw_pivot, display_name, brand, size=1024
                )
                mat_images[btkey] = composed_im
                decoded_tex_cache[btkey] = composed_im

    # Exterior cabin (seen through crystal-clear glass in Showroom & Chase Cam) keeps FULL seats, headrests & 1K detail!
    # Closed-Cabin Exterior-Envelope Containment Clamp: strictly clip any interior/harness/grille/rod triangle
    # protruding outside the car's exterior body+windows shell in _a.m3g (cures all 10 confirmed closed-cabin
    # exterior protrusion offenders without touching real interior seats, dashboard, rollcage, or steering wheel!).
    _cab_source_sms = list(buckets["interior"]) + list(buckets["steering_wheel"])
    _ext_env_list = [
        sm.positions
        for _ebk in ("ext", "windows", "lights", "misc")
        for sm in buckets[_ebk]
        if len(sm.positions) >= 3
    ]
    _ext_env_pts = np.vstack(_ext_env_list) if _ext_env_list else np.zeros((0, 3), dtype=np.float32)
    _nz_env = 24
    _env_z_edges: np.ndarray | None = None
    _env_z_xmin: np.ndarray | None = None
    _env_z_xmax: np.ndarray | None = None
    _env_z_ymin: np.ndarray | None = None
    _env_z_ymax: np.ndarray | None = None
    _env_s_zmin = float(bmin[2])
    _env_s_zmax = float(bmax[2])
    _env_s_ymin = float(bmin[1])
    if len(_ext_env_pts) >= 8:
        _env_s_zmin = float(_ext_env_pts[:, 2].min())
        _env_s_zmax = float(_ext_env_pts[:, 2].max())
        _env_s_ymin = float(_ext_env_pts[:, 1].min())
        _env_z_edges = np.linspace(_env_s_zmin - 0.01, _env_s_zmax + 0.01, _nz_env + 1)
        _s_zi_env = np.clip(np.searchsorted(_env_z_edges, _ext_env_pts[:, 2]) - 1, 0, _nz_env - 1)
        _env_z_xmin = np.full(_nz_env, float(_ext_env_pts[:, 0].min()))
        _env_z_xmax = np.full(_nz_env, float(_ext_env_pts[:, 0].max()))
        _env_z_ymin = np.full(_nz_env, _env_s_ymin)
        _env_z_ymax = np.full(_nz_env, float(_ext_env_pts[:, 1].max()))
        for _be in range(_nz_env):
            _me = np.abs(_s_zi_env - _be) <= 1
            if int(_me.sum()) >= 12:
                _sub_e = _ext_env_pts[_me]
                _env_z_xmin[_be] = float(_sub_e[:, 0].min())
                _env_z_xmax[_be] = float(_sub_e[:, 0].max())
                _env_z_ymin[_be] = min(float(_sub_e[:, 1].min()), _env_s_ymin + 0.25)
                _env_z_ymax[_be] = float(_sub_e[:, 1].max())

    if _env_z_edges is not None and len(buckets["interior"]) > 0:
        _clamped_cab_int: list[SubMeshData] = []
        _orig_cab_v = sum(len(s.positions) for s in buckets["interior"])
        _y_floor_min_env = max(_env_s_ymin - 0.005, 0.042)
        for _sm_c in buckets["interior"]:
            if len(_sm_c.indices) < 3 or len(_sm_c.positions) < 3:
                continue
            _tc = _sm_c.indices.reshape(-1, 3)
            _p0c, _p1c, _p2c = _sm_c.positions[_tc[:, 0]], _sm_c.positions[_tc[:, 1]], _sm_c.positions[_tc[:, 2]]
            _iz0 = np.clip(np.searchsorted(_env_z_edges, _p0c[:, 2]) - 1, 0, _nz_env - 1)
            _iz1 = np.clip(np.searchsorted(_env_z_edges, _p1c[:, 2]) - 1, 0, _nz_env - 1)
            _iz2 = np.clip(np.searchsorted(_env_z_edges, _p2c[:, 2]) - 1, 0, _nz_env - 1)
            _zmin_t = np.minimum(np.minimum(_p0c[:, 2], _p1c[:, 2]), _p2c[:, 2])
            _zmax_t = np.maximum(np.maximum(_p0c[:, 2], _p1c[:, 2]), _p2c[:, 2])
            _ok_c = (
                (_zmin_t >= _env_s_zmin - 0.008)
                & (_zmax_t <= _env_s_zmax + 0.008)
                & (_p0c[:, 1] >= np.maximum(_env_z_ymin[_iz0] - 0.025, _y_floor_min_env))
                & (_p1c[:, 1] >= np.maximum(_env_z_ymin[_iz1] - 0.025, _y_floor_min_env))
                & (_p2c[:, 1] >= np.maximum(_env_z_ymin[_iz2] - 0.025, _y_floor_min_env))
            )
            if not is_open_cockpit:
                _ok_c = (
                    _ok_c
                    & (_p0c[:, 0] >= _env_z_xmin[_iz0] - 0.018) & (_p0c[:, 0] <= _env_z_xmax[_iz0] + 0.018)
                    & (_p1c[:, 0] >= _env_z_xmin[_iz1] - 0.018) & (_p1c[:, 0] <= _env_z_xmax[_iz1] + 0.018)
                    & (_p2c[:, 0] >= _env_z_xmin[_iz2] - 0.018) & (_p2c[:, 0] <= _env_z_xmax[_iz2] + 0.018)
                    & (_p0c[:, 1] <= _env_z_ymax[_iz0] + 0.020)
                    & (_p1c[:, 1] <= _env_z_ymax[_iz1] + 0.020)
                    & (_p2c[:, 1] <= _env_z_ymax[_iz2] + 0.020)
                )
            if np.all(_ok_c):
                _clamped_cab_int.append(_sm_c)
            elif np.any(_ok_c):
                _u_cc, _inv_cc = np.unique(_tc[_ok_c], return_inverse=True)
                _clamped_cab_int.append(
                    SubMeshData(
                        _sm_c.positions[_u_cc], _sm_c.normals[_u_cc], _sm_c.uvs[_u_cc],
                        _inv_cc.ravel().astype(np.uint32), _sm_c.tex_key, _sm_c.name,
                        is_rear_brake=_sm_c.is_rear_brake, is_priority_tex=_sm_c.is_priority_tex,
                        mat_name=_sm_c.mat_name, is_alpha=_sm_c.is_alpha, pbr_uv1=_sm_c.pbr_uv1,
                    )
                )
        _kept_cab_v = sum(len(s.positions) for s in _clamped_cab_int)
        if _clamped_cab_int and _kept_cab_v >= max(3, int(_orig_cab_v * 0.35)):
            _cab_source_sms = _clamped_cab_int + list(buckets["steering_wheel"])

    cab_atlas_dim = min(1024, max_tex_dim)
    cab_p, cab_n, cab_uv, cab_i, cab_atlas = pack_bucket_and_atlas(
        _cab_source_sms, mat_images, atlas_size=cab_atlas_dim, max_verts=55000, fallback_rgba=(38, 40, 44, 255)
    )

    # First-person Cockpit Cam (_int_a.m3g / _int_b.m3g ONLY):
    # Center the driver headrest/seat-backrest exclusion corridor strictly on the driver torso/head lane
    # (NEVER reaching the left/right door panels or A/B-pillars!) while clearing unnamed headrests cleanly up to headliner!
    # CRITICAL: NEVER match bare "driver" as a substring — AC mods like Ferrari Purosangue name the entire left door
    # `DriverDoor_LeatherMainINT`, `DriverDoor_PianoBlackINTBig`, `DriverDoorCarbonTrimINT`, etc.!
    cockpit_seat_skip = (
        "seat", "headrest", "chair", "bolster", "harness", "backrest", "cushion",
        "pillow", "belt", "cinture", "arneses", "zuoyi", "touzhen",
        "siege", "sedile", "asiento", "sitz", "banco",
        "door_dside_r", "door_pside_r", "rear_door", "door_rl", "door_rr",
        "driver_body", "driver_head", "driver_helmet", "driver_suit", "driver_arm",
        "driver_hand", "driver_glove", "driver_torso", "driver_leg", "driver_hr",
        "driver_3d", "driver3d", "pilota", "helmet", "visor",
    )
    _re_seat_multilang = re.compile(r"si+e+ge+")
    _driver_safe_part_tokens = (
        "door", "panel", "mirror", "dash", "trim", "glass", "window", "leather",
        "carbon", "plastic", "chrome", "speaker", "handle", "sill", "pillar",
        "screen", "display", "cluster", "console", "side", "pedal", "floor",
        "carpet", "vent", "gauge", "button", "switch", "emissive", "alcantara",
        "metal", "bodypaint", "int",
    )

    def _is_cockpit_seat_or_driver_figure(nl_str: str) -> bool:
        if any(tok in nl_str for tok in cockpit_seat_skip):
            return True
        if _re_seat_multilang.search(nl_str):
            return True
        if "driver" in nl_str and not any(st in nl_str for st in _driver_safe_part_tokens):
            return True
        return False
    cockpit_sms: list[SubMeshData] = []
    cam_ac_x = float(sw_pivot[0])
    cam_ac_y = float(sw_pivot[1]) + (donor_cam_y_world - target_sw_y - cockpit_shift_y) / s_cockpit
    cam_ac_z = float(sw_pivot[2]) + (desired_eye_dz - cockpit_shift_z) / s_cockpit
    _raw_int_verts = sum(len(sm_v.positions) for sm_v in buckets["interior"])
    _is_ultra_hp_cabin = (not is_open_cockpit) and (_raw_int_verts > 180000)
    z_cabin_back = max(float(eye_rr3[2]), cam_ac_z) + (0.52 if is_open_cockpit else (0.04 if _is_ultra_hp_cabin else 0.28))
    y_cabin_floor_clip = -10.0 if is_open_cockpit else max(0.14, float(sw_pivot[1]) - (0.36 if _is_ultra_hp_cabin else 0.44))
    # Keep passenger door & right bolster intact while trimming far unseen outer door-skin/trim on >250k cabins
    _x_cabin_far_clip = 1.48 if ((not is_open_cockpit) and _raw_int_verts > 250000) else (1.85 if ((not is_open_cockpit) and _raw_int_verts > 200000) else 0.0)
    ex_x, ex_y, ex_z = cam_ac_x, cam_ac_y, cam_ac_z
    # Door-, A-pillar- & headliner-safe horizontal/vertical bounds (supports LHD, RHD & center-seat F1/LMP!)
    # CRITICAL: Keep hb_x strictly inboard of A-pillars AND keep hb_z0 strictly BEHIND camera eye AND keep
    # y_roof_keep strictly BELOW true local cabin_roof_y so headbox ONLY removes seatbacks/headrests and
    # NEVER carves holes in windshield headers, rearview mirror stalks, roofs, or A-pillars!
    x_pillar_safe = max(0.28, car_half_w * 0.56)
    if abs(ex_x) < 0.12:
        hb_x0 = max(ex_x - 0.18, -x_pillar_safe)
        hb_x1 = min(ex_x + 0.18, x_pillar_safe)
    elif ex_x < 0.0:
        hb_x0 = max(ex_x - 0.16, -x_pillar_safe)
        hb_x1 = ex_x + 0.18
    else:
        hb_x0 = ex_x - 0.18
        hb_x1 = min(ex_x + 0.16, x_pillar_safe)
    y_roof_keep = min(cabin_roof_y - 0.15, float(eye_rr3[1]) + 0.04)
    hb_z0 = max(ex_z + 0.04, float(sw_pivot[2]) + 0.22)

    def _clip_for_cockpit_camera(sm: SubMeshData, skip_seats: bool = True) -> SubMeshData | None:
        _sem_sm = "" if (_node_name_stem(sm.name.lower()) in generic_name_stems) else sm.name.lower()
        nl = f"{_sem_sm} {sm.mat_name} {sm.tex_key}".lower()
        if skip_seats and _is_cockpit_seat_or_driver_figure(nl):
            return None
        if _is_ultra_hp_cabin and any(k in nl for k in ("pedal", "carpet", "overmat", "kovriki", "floor_mat")):
            return None
        tris_c = sm.indices.reshape(-1, 3)
        xc = sm.positions[tris_c, 0].mean(axis=1)
        yc = sm.positions[tris_c, 1].mean(axis=1)
        zc = sm.positions[tris_c, 2].mean(axis=1)
        # Strictly clear driver seat/headrest lane BEHIND camera eye while keeping doors, A/B-pillars & roof 100% intact!
        in_headbox = (
            (xc > hb_x0)
            & (xc < hb_x1)
            & (zc > hb_z0)
            & (zc < z_cabin_back + 0.10)
            & (yc > float(sw_pivot[1]) - 0.42)
            & (yc < y_roof_keep)
        )
        keep_c = ((zc <= z_cabin_back) | ((yc >= cabin_roof_y - 0.16) & (zc <= max(z_cabin_back, cam_ac_z + 0.30)))) & (yc >= y_cabin_floor_clip) & (~in_headbox)
        # Closed-cabin front firewall & hood-poke containment guard:
        # Clips stray front-bumper/grille/horn/engine-bay meshes placed under COCKPIT_HR (e.g. wuling_hongguang
        # plastic_3 at Z=-1.80, strider_evoix_fury HELLA_SPEAKER at Z=-2.00) and any triangle poking above the
        # exterior hood ahead of the cowl (zc < sw_pivot.z - 0.45)!
        if not is_open_cockpit:
            _z_fw_min = float(sw_pivot[2]) - 0.78
            keep_c = keep_c & (zc >= _z_fw_min)
            # On ultra-high-poly closed cabins (>180k raw verts), prune strictly hidden deep under-dash
            # firewall cavities (Z < sw_z - 0.56 AND Y < sw_y + 0.02) while preserving 100% of upper dash top!
            if _is_ultra_hp_cabin and (not sm.is_priority_tex) and ("__disp" not in sm.tex_key):
                keep_c = keep_c & (~((zc < float(sw_pivot[2]) - 0.56) & (yc < float(sw_pivot[1]) + 0.02)))
            if _env_z_edges is not None and _env_z_ymax is not None:
                _iz_c = np.clip(np.searchsorted(_env_z_edges, zc) - 1, 0, _nz_env - 1)
                _in_hood_zone = zc < (float(sw_pivot[2]) - 0.45)
                keep_c = keep_c & ((~_in_hood_zone) | (yc <= _env_z_ymax[_iz_c] + 0.020))
        # Clip GT3 right-side / window safety-net straps disguised under 'seatbelt'/'belt'/'harness' materials
        # (e.g. bmw_m4_gt3_sim_dream Mesh_0156 mat='seatbelt' hanging vertically at eye level forward of chest!)
        if any(k in nl for k in ("seatbelt", "seat_belt", "harness", "belt", "tow_black")):
            is_overhead_net_strap = (yc > float(sw_pivot[1]) + 0.05) & (zc < float(sw_pivot[2]) + 0.35)
            keep_c = keep_c & (~is_overhead_net_strap)
        # Lossless 7-Point Cockpit Back-Face Culling on high-poly closed-cabin interiors (>100k raw verts):
        # Removes 100% GPU-hardware-culled back-sides of double-walled Forza/AC dashboards, consoles, vents &
        # headliners BEFORE decimation (strictly requiring BOTH geometric face normal AND vertex normal to face
        # away from ALL 7 cockpit head-movement box positions so ZERO visible or inverted-winding surfaces are touched!).
        # Doubles effective VBO resolution on hero dashboards/vents AND eliminates front-vs-back shell collapse!
        if (not is_open_cockpit) and (_raw_int_verts > 100000) and (not sm.is_priority_tex) and ("__mirg" not in sm.tex_key) and ("__disp" not in sm.tex_key):
            _p0_b, _p1_b, _p2_b = sm.positions[tris_c[:, 0]], sm.positions[tris_c[:, 1]], sm.positions[tris_c[:, 2]]
            _fn_b = np.cross(_p1_b - _p0_b, _p2_b - _p0_b)
            _fn_bl = np.linalg.norm(_fn_b, axis=1, keepdims=True)
            _fn_bu = np.where(_fn_bl > 1e-9, _fn_b / np.maximum(_fn_bl, 1e-9), 0.0)
            _vn_b = sm.normals[tris_c[:, 0]] + sm.normals[tris_c[:, 1]] + sm.normals[tris_c[:, 2]]
            _vn_bl = np.linalg.norm(_vn_b, axis=1, keepdims=True)
            _vn_bu = np.where(_vn_bl > 1e-9, _vn_b / np.maximum(_vn_bl, 1e-9), 0.0)
            _tc_b = np.stack([xc, yc, zc], axis=1)
            _all_back = np.ones(len(tris_c), dtype=bool)
            for _ox_b, _oy_b, _oz_b in (
                (0.0, 0.0, 0.0), (-0.28, 0.0, 0.0), (0.28, 0.0, 0.0),
                (0.0, 0.12, 0.0), (0.0, -0.15, 0.0), (0.0, 0.0, -0.24), (0.0, 0.0, 0.24),
            ):
                _ep = np.array([ex_x + _ox_b, ex_y + _oy_b, ex_z + _oz_b], dtype=np.float32)
                _dv = _ep[None, :] - _tc_b
                _dl = np.linalg.norm(_dv, axis=1) + 1e-6
                _df = np.sum(_fn_bu * _dv, axis=1) / _dl
                _dn = np.sum(_vn_bu * _dv, axis=1) / _dl
                _all_back &= (_df < -0.18) & (_dn < -0.12)
            keep_c = keep_c & (~_all_back)
        if _x_cabin_far_clip > 0.0:
            keep_c = keep_c & (np.abs(xc - ex_x) <= _x_cabin_far_clip)
        if np.all(keep_c):
            return sm
        if not np.any(keep_c):
            return None
        st = tris_c[keep_c]
        u_c, inv_c = np.unique(st, return_inverse=True)
        return SubMeshData(
            sm.positions[u_c], sm.normals[u_c], sm.uvs[u_c],
            inv_c.ravel().astype(np.uint32), sm.tex_key, sm.name,
            is_rear_brake=sm.is_rear_brake, is_priority_tex=sm.is_priority_tex,
            mat_name=sm.mat_name, pbr_uv1=sm.pbr_uv1,
        )

    def _make_double_sided_sm(sm: SubMeshData, offset: float = 0.0006) -> SubMeshData:
        if len(sm.indices) < 3 or len(sm.positions) < 3:
            return sm
        vc = len(sm.positions)
        t_orig = sm.indices.reshape(-1, 3)
        t_back = t_orig[:, [0, 2, 1]] + vc
        p_out = np.vstack([sm.positions, sm.positions - sm.normals * np.float32(offset)])
        n_out = np.vstack([sm.normals, -sm.normals])
        uv_out = np.vstack([sm.uvs, sm.uvs])
        i_out = np.concatenate([t_orig.reshape(-1), t_back.reshape(-1)]).astype(np.uint32)
        return SubMeshData(
            p_out, n_out, uv_out, i_out, sm.tex_key, sm.name,
            is_rear_brake=sm.is_rear_brake, is_priority_tex=sm.is_priority_tex,
            mat_name=sm.mat_name, pbr_uv1=sm.pbr_uv1,
        )

    # Systemic side-mirror stalk & housing rescue from misc (fixes 39/42 AC cars including Lynk & Co 03+!):
    # Extract ALL misc triangles in the side-mirror stalk/housing zone, deduplicate identical-bbox pure-black
    # back-face twins (e.g. mesh_482 Black0 duplicating mesh_164 blackBRF), make stalks/housings double-sided
    # so single-sided outer carbon/plastic mirror shells NEVER turn see-through from inside, and place them
    # at the FRONT of cockpit_sms so they ALWAYS land in LOD_A_INT_INTERIOR_mm_int!
    z_hood_split = min(-0.55, float(sw_pivot[2]) - 0.28)
    x_mir_stalk_thr = max(0.58, car_half_w * 0.68)
    y_mir_stalk_min = max(0.42, cabin_roof_y * 0.44)
    z_mir_stalk_min = z_hood_split - 0.30
    z_mir_stalk_max = ex_z + 0.20
    # NOTE: NEVER exclude 'chassis' (LMH/GT3 carbon monocoque & A-pillars!) or generic Blender prefixes like Temerario's 'GrilleAlpha9_*'!
    _misc_ext_exclude = (
        "bumper", "splitter", "diffuser", "exhaust", "muffler", "pipe",
        "underbody", "undercarriage", "chassis_bottom", "engine", "radiator",
        "cooler", "intercooler", "wiper", "plate", "license", "badge", "logo",
        "emblem", "wing", "spoiler", "fender", "skirt", "tow", "hook", "antenna",
        "sticker", "decal", "banner", "num_g", "w_num",
        "seal_epdm", "weatherstrip", "door_seal", "fleece", "doors__ext__",
    )
    if not is_open_cockpit:
        _misc_ext_exclude = _misc_ext_exclude + ("susp", "strut", "spring", "grill", "grille")
    mirror_stalk_sms: list[SubMeshData] = []
    seen_stalk_boxes: list[tuple[np.ndarray, np.ndarray]] = []
    # Sort so non-Black0 / higher-detail meshes come before pure-black inverted duplicates
    misc_sorted = sorted(
        buckets["misc"],
        key=lambda s: (1 if ("black0" in s.mat_name.lower() or "000000ff" in s.tex_key.lower()) else 0),
    )

    def _misc_sem_label(sm: SubMeshData) -> str:
        sem_n = "" if (_node_name_stem(sm.name.lower()) in generic_name_stems) else sm.name.lower()
        return f"{sem_n} {sm.mat_name} {sm.tex_key}".lower()

    for sm in misc_sorted:
        if len(sm.indices) < 3 or len(sm.positions) < 3:
            continue
        _ml = _misc_sem_label(sm)
        if any(tok in _ml for tok in _misc_ext_exclude):
            continue
        tris_m = sm.indices.reshape(-1, 3)
        xc_m = sm.positions[tris_m, 0].mean(axis=1)
        yc_m = sm.positions[tris_m, 1].mean(axis=1)
        zc_m = sm.positions[tris_m, 2].mean(axis=1)
        is_stalk_tri = (
            (np.abs(xc_m) > x_mir_stalk_thr)
            & (yc_m > y_mir_stalk_min)
            & (zc_m >= z_mir_stalk_min)
            & (zc_m <= z_mir_stalk_max)
        )
        if not np.any(is_stalk_tri):
            continue
        st_tris = tris_m[is_stalk_tri]
        u_st, inv_st = np.unique(st_tris, return_inverse=True)
        st_pos = sm.positions[u_st]
        st_min, st_max = st_pos.min(axis=0), st_pos.max(axis=0)
        # Skip exact-bbox duplicate (e.g. Black0 inverted copy sitting on top of blackBRF)
        is_dup_stalk = any(
            float(np.max(np.abs(st_min - b0))) < 0.015 and float(np.max(np.abs(st_max - b1))) < 0.015
            for b0, b1 in seen_stalk_boxes
        )
        if is_dup_stalk:
            continue
        seen_stalk_boxes.append((st_min, st_max))
        stalk_sm = SubMeshData(
            st_pos, sm.normals[u_st], sm.uvs[u_st], inv_st.ravel().astype(np.uint32),
            sm.tex_key, sm.name, is_priority_tex=(len(st_pos) <= 1500), mat_name=sm.mat_name, pbr_uv1=sm.pbr_uv1,
        )
        if len(st_pos) <= 1100:
            mirror_stalk_sms.append(_make_double_sided_sm(stalk_sm, offset=0.0012))
        else:
            mirror_stalk_sms.append(stalk_sm)

    # Build priority-ordered cockpit_sms: mirror stalks/housings & screens FIRST, then full interior, then misc cabin trim
    cockpit_sms.extend(mirror_stalk_sms)
    screen_sms: list[SubMeshData] = []
    other_int_sms: list[SubMeshData] = []
    for sm in buckets["interior"]:
        clipped = _clip_for_cockpit_camera(sm, skip_seats=True)
        if clipped is not None:
            # Post-decimation inward backing handles single-sided door cards cleanly without
            # pre-decimation vertex doubling or coarse-cell cluster Z-fighting.
            if clipped.is_priority_tex:
                screen_sms.append(clipped)
            else:
                other_int_sms.append(clipped)
    cockpit_sms.extend(screen_sms)
    cockpit_sms.extend(other_int_sms)
    if not screen_sms and not other_int_sms and buckets["interior"]:
        cockpit_sms.extend(buckets["interior"])

    # Systemic cabin-envelope TRIANGLE clipping for misc meshes (carbon monocoques, A-pillars, windshield rubber frames,
    # roof arches, console trim, and F1 front suspension wishbones!): NEVER reject whole-car carbon/plastic meshes just
    # because span_z > 2.60m! Clip strictly by triangle centroid into the cabin envelope and make upper roof/pillar trim double-sided!
    z_cab_min = (float(sw_pivot[2]) - 1.65) if is_open_cockpit else (float(sw_pivot[2]) - 0.76)
    z_cab_max = z_cabin_back
    for sm in misc_sorted:
        if len(sm.positions) < 3 or len(sm.indices) < 3:
            continue
        if sm.is_alpha:
            continue
        _ml = _misc_sem_label(sm)
        if any(tok in _ml for tok in _misc_ext_exclude):
            continue
        if "black0" in sm.mat_name.lower():
            continue
        tris_m = sm.indices.reshape(-1, 3)
        yc_m = sm.positions[tris_m, 1].mean(axis=1)
        zc_m = sm.positions[tris_m, 2].mean(axis=1)
        cab_mask = (yc_m >= max(0.08, y_cabin_floor_clip)) & (zc_m >= z_cab_min) & (zc_m <= z_cab_max)
        if not np.any(cab_mask):
            continue
        st_m = tris_m[cab_mask]
        u_m, inv_m = np.unique(st_m, return_inverse=True)
        cab_sm = SubMeshData(
            sm.positions[u_m], sm.normals[u_m], sm.uvs[u_m], inv_m.ravel().astype(np.uint32),
            sm.tex_key, sm.name, is_priority_tex=sm.is_priority_tex, mat_name=sm.mat_name, pbr_uv1=sm.pbr_uv1,
        )
        clipped = _clip_for_cockpit_camera(cab_sm, skip_seats=True)
        if clipped is not None:
            # Post-decimation inward backing handles upper roof/A-pillar trim cleanly without
            # pre-decimation vertex doubling or coarse-cell cluster Z-fighting.
            cockpit_sms.append(clipped)
    if not cockpit_sms and buckets["misc"]:
        for sm in buckets["misc"]:
            clipped = _clip_for_cockpit_camera(sm, skip_seats=False)
            if clipped is not None:
                cockpit_sms.append(clipped)

    # Keep steering wheel strictly centered at local (0, 0, 0) on POINT_STEERING_WHEEL
    # (NEVER add a Z offset -> RR3 applies a ~25-deg steering-column tilt that would lift the wheel!)
    sw_centered = [
        SubMeshData(
            (sm.positions - sw_pivot.astype(np.float32)) * np.float32(s_sw_cockpit),
            sm.normals, sm.uvs, sm.indices, sm.tex_key, sm.name,
            is_priority_tex=sm.is_priority_tex, mat_name=sm.mat_name, pbr_uv1=sm.pbr_uv1,
        )
        for sm in buckets["steering_wheel"]
    ]

    # Auto-detect primary driver instrument cluster / steering-wheel LCD and bind to dedicated
    # top-left (0, 0, 512, 256) slot for real-time 20Hz Switch cockpit telemetry!
    live_dash_meta = _detect_and_bind_live_dash_lcd(
        cockpit_sms=cockpit_sms,
        sw_centered=sw_centered,
        mat_images=mat_images,
        sw_pivot=sw_pivot,
        s_sw_cockpit=s_sw_cockpit,
        is_open_cockpit=is_open_cockpit,
        display_name=display_name,
        car_dir_name=car_dir.name,
        physics_meta=physics_meta,
    )

    # Demote replaced dead-cluster tex_key from hero quadrant priority when no other active display mesh uses it
    # (frees full 1024x1024 hero quadrant for real center infotainment tablets like SU7 Ultra HyperOS!).
    _demoted_int_keys: set[str] = set()
    _demoted_sw_keys: set[str] = set()
    if live_dash_meta and "_replaced_tex_key" in live_dash_meta:
        _rep_tk = str(live_dash_meta.pop("_replaced_tex_key"))
        if live_dash_meta["target"] == "int":
            _still_used_prio = any(
                sm.tex_key == _rep_tk and sm.is_priority_tex and not sm.name.endswith("_back")
                for sm in cockpit_sms
            )
            if not _still_used_prio:
                _demoted_int_keys.add(_rep_tk)
        else:
            _still_used_prio = any(
                sm.tex_key == _rep_tk and sm.is_priority_tex and not sm.name.endswith("_back")
                for sm in sw_centered
            )
            if not _still_used_prio:
                _demoted_sw_keys.add(_rep_tk)

    # CRITICAL ENGINE CONSTRAINT: On donor 2000_nissan_silvias15, LOD_A_INT_INTERIOR_mm_int and
    # LOD_A_INT_BODY_mm_int are 100% guaranteed rendered every frame, and RR3 CreateCombinedBufferObjects
    # splits VBOs at 0x8000 (32,768) vertices. Now that soup-free UV tile deduplication cuts interior
    # vertex count by up to 5x, packing <= 56,000 welded vertices across 2 clean <= 31,000-vert M3G chunks
    # yields HIGHER true geometric detail while staying strictly below RR3's 32,000-vert VBO limit!
    # Systemic SW-to-Cluster Sightline Guard: when a closed-cabin car has a behind-wheel live cluster
    # (e.g. Ferrari Purosangue ClusterScreen whose bottom edge starts right at sw_pivot.y!), verify the
    # cluster bottom clears the steering wheel hub/spokes and nudge ONLY POINT_STEERING_WHEEL.y gently
    # downward (strictly inside Stock S15 eye_dy <= 0.268m!) so GEAR / SPEED / L1 / OIL-TYR stay unobstructed!
    sw_point_y_nudge = 0.0
    if (not is_open_cockpit) and live_dash_meta and live_dash_meta.get("target") == "int":
        _ld_sms = [s for s in cockpit_sms if s.tex_key == "__live_dash_lcd" and len(s.positions) > 0]
        if _ld_sms:
            _ld_w = _cockpit_xform(np.vstack([s.positions for s in _ld_sms]))
            _cl_bot_rel = float(_ld_w[:, 1].min()) - float(sw_anchor_world[1])
            if _cl_bot_rel < 0.025:
                _want_sw_drop = min(0.032, 0.028 - _cl_bot_rel)
                _max_sw_drop = max(0.0, float(sw_anchor_world[1]) - (donor_cam_y_world - 0.268))
                sw_point_y_nudge = -min(_want_sw_drop, _max_sw_drop)

            # Systemic Oversized Behind-Wheel Cluster Aperture Fit (e.g. Ferrari Purosangue 43.6x13.7cm
            # panoramic cowl ClusterScreen whose top +36% & outer wings sit physically behind the thick
            # Ferrari steering-wheel rim!): project active [0..1]x[0..1] live-dash UV strictly into the
            # camera-visible inner steering-wheel aperture (clamping rim-covered outer bezel to dark OLED
            # edge [0.004..0.996]) while leaving properly-fitted clusters (Bentley, SU7, M4 GT3) untouched!
            _sw_pts_r = [s.positions for s in sw_centered if len(s.positions) > 0]
            if _sw_pts_r:
                _sp_all = np.vstack(_sw_pts_r)
                _sw_r_eff = float(np.percentile(np.sqrt(_sp_all[:, 0] ** 2 + _sp_all[:, 1] ** 2), 98))
                _dz_sw = max(0.20, float(donor_cam_z_world) - float(sw_anchor_world[2]))
                _sw_y_eff = float(sw_anchor_world[1]) + float(sw_point_y_nudge)
                _sw_top_ang = (_sw_y_eff + _sw_r_eff - float(donor_cam_y_world)) / _dz_sw
                _sw_halfx_ang = _sw_r_eff / _dz_sw
                _dz_cl = np.maximum(0.20, float(donor_cam_z_world) - _ld_w[:, 2])
                _x_ang_cl = (_ld_w[:, 0] - float(sw_anchor_world[0])) / _dz_cl
                _y_ang_cl = (_ld_w[:, 1] - float(donor_cam_y_world)) / _dz_cl
                _cl_y_bot = float(_y_ang_cl.min())
                _cl_y_top = float(_y_ang_cl.max())
                _cl_halfx = max(abs(float(_x_ang_cl.min())), abs(float(_x_ang_cl.max())))
                # Only trigger on genuine behind-wheel screens (NOT overhead PHUDs sitting above the wheel!)
                if (
                    (_cl_y_top - _cl_y_bot) > 0.05
                    and _cl_halfx > 0.12
                    and (_sw_top_ang - _cl_y_bot) > 0.075
                    and (_cl_y_top > _sw_top_ang + 0.005 or _cl_halfx > _sw_halfx_ang * 0.62)
                ):
                    _x_lim = min(_cl_halfx, _sw_halfx_ang * 0.56)
                    _y_hi = min(_cl_y_top, _sw_top_ang - 0.012)
                    _y_lo = _cl_y_bot
                    for _ci, _csm in enumerate(cockpit_sms):
                        if _csm.tex_key != "__live_dash_lcd" or len(_csm.positions) < 3 or len(_csm.indices) < 3:
                            continue
                        _p_sub = _csm.positions.copy()
                        _n_sub = _csm.normals.copy()
                        _t_sub = _csm.indices.reshape(-1, 3).copy()
                        # Subdivide coarse screen quads (edge > 1.8cm) up to 3 passes so UV clamp boundary
                        # stays crisp (<7mm) even on 4-vert quads or 2-row curved ribbons!
                        for _spass in range(3):
                            _e0 = np.linalg.norm(_p_sub[_t_sub[:, 1]] - _p_sub[_t_sub[:, 0]], axis=1)
                            _e1 = np.linalg.norm(_p_sub[_t_sub[:, 2]] - _p_sub[_t_sub[:, 1]], axis=1)
                            _e2 = np.linalg.norm(_p_sub[_t_sub[:, 0]] - _p_sub[_t_sub[:, 2]], axis=1)
                            _big_s = np.maximum(np.maximum(_e0, _e1), _e2) > 0.018
                            if not np.any(_big_s) or len(_t_sub) + int(_big_s.sum()) > 3000:
                                break
                            _k_s = _t_sub[~_big_s]
                            _s_s = _t_sub[_big_s]
                            _a_s, _b_s, _c_s = _s_s[:, 0], _s_s[:, 1], _s_s[:, 2]
                            _w_s = np.argmax(np.stack([_e0[_big_s], _e1[_big_s], _e2[_big_s]], axis=1), axis=1)
                            _ep0 = np.where(_w_s == 0, _a_s, np.where(_w_s == 1, _b_s, _c_s))
                            _ep1 = np.where(_w_s == 0, _b_s, np.where(_w_s == 1, _c_s, _a_s))
                            _ek = (np.minimum(_ep0, _ep1).astype(np.uint64) << np.uint64(32)) | np.maximum(_ep0, _ep1).astype(np.uint64)
                            _, _ef, _ei = np.unique(_ek, return_index=True, return_inverse=True)
                            _base_s = len(_p_sub)
                            _p_sub = np.vstack([_p_sub, 0.5 * (_p_sub[_ep0[_ef]] + _p_sub[_ep1[_ef]])])
                            _nn_s = _n_sub[_ep0[_ef]] + _n_sub[_ep1[_ef]]
                            _nl_s = np.linalg.norm(_nn_s, axis=1, keepdims=True)
                            _n_sub = np.vstack([_n_sub, np.where(_nl_s > 1e-6, _nn_s / np.maximum(_nl_s, 1e-6), np.array([0.0, 0.0, 1.0], dtype=np.float32))])
                            _mid_s = (_base_s + _ei).astype(np.uint32)
                            _t1_s = np.stack([_a_s, np.where(_w_s == 0, _mid_s, _b_s), np.where(_w_s == 0, _c_s, _mid_s)], axis=1)
                            _t2_s = np.stack([np.where(_w_s == 1, _a_s, _mid_s), np.where(_w_s == 1, _mid_s, _b_s), _c_s], axis=1)
                            _t_sub = np.vstack([_k_s, _t1_s, _t2_s])
                        _pw_sub = _cockpit_xform(_p_sub)
                        _dz_s = np.maximum(0.20, float(donor_cam_z_world) - _pw_sub[:, 2])
                        _xa_s = (_pw_sub[:, 0] - float(sw_anchor_world[0])) / _dz_s
                        _ya_s = (_pw_sub[:, 1] - float(donor_cam_y_world)) / _dz_s
                        _u_fit = np.clip((_xa_s + _x_lim) / max(2.0 * _x_lim, 1e-4), 0.004, 0.996)
                        _v_fit = np.clip((_y_hi - _ya_s) / max(_y_hi - _y_lo, 1e-4), 0.004, 0.996)
                        _uv_fit = np.stack([_u_fit, _v_fit], axis=1).astype(np.float32)
                        cockpit_sms[_ci] = SubMeshData(
                            _p_sub, _n_sub, _uv_fit, _t_sub.reshape(-1).astype(np.uint32),
                            _csm.tex_key, _csm.name,
                            is_rear_brake=_csm.is_rear_brake, is_priority_tex=_csm.is_priority_tex,
                            mat_name=_csm.mat_name, is_alpha=_csm.is_alpha, pbr_uv1=_csm.pbr_uv1,
                        )

    int_atlas_dim = min(2048, max_tex_dim)
    # Focus box covers 100% of the visible hero cockpit (gauge arch, upper & lower center console,
    # twin chrome vents, right bolster, left door card, and windshield header) down to `sw_y - 0.36`!
    _cockpit_focus_box = (
        (
            float(sw_pivot[0]) - (1.15 if float(sw_pivot[0]) > 0.08 else 0.68),
            float(sw_pivot[0]) + (0.68 if float(sw_pivot[0]) > 0.08 else 1.15),
            float(sw_pivot[1]) - 0.36,
            max(float(sw_pivot[2]) + 0.24, cam_ac_z - 0.02),
        )
        if (not is_open_cockpit)
        else None
    )

    def _pack_cockpit_interior(v_budget: int):
        return pack_bucket_and_atlas(
            cockpit_sms,
            mat_images,
            atlas_size=int_atlas_dim,
            max_verts=v_budget,
            fallback_rgba=(52, 56, 62, 255),
            protect_priority_decimation=True,
            reserved_live_dash_key="__live_dash_lcd" if (live_dash_meta and live_dash_meta["target"] == "int") else None,
            max_cell=0.0,
            max_stretch_ratio=0.0,
            allow_area_prune=False,
            return_uv1=True,
            demoted_keys=_demoted_int_keys,
            focus_box=_cockpit_focus_box,
        )

    int_p, int_n, int_uv, int_i, int_atlas, int_uv1 = _pack_cockpit_interior(59500)
    if len(int_p) > 0:
        int_p = _cockpit_xform(int_p)

    sw_atlas_dim = min(1024, max_tex_dim)
    sw_p, sw_n, sw_uv, sw_i, sw_atlas, sw_uv1 = pack_bucket_and_atlas(
        sw_centered,
        mat_images,
        atlas_size=sw_atlas_dim,
        max_verts=24000,
        fallback_rgba=(28, 30, 34, 255),
        protect_priority_decimation=True,
        reserved_live_dash_key="__live_dash_lcd" if (live_dash_meta and live_dash_meta["target"] == "sw") else None,
        allow_area_prune=False,
        return_uv1=True,
        demoted_keys=_demoted_sw_keys,
    )

    # Pack rim (top half) & matte rubber tyre (bottom half) into ONE shared wheel_atlas, while keeping
    # rim & tyre meshes SEPARATE so rims use metallic mm_wheel and tyres use matte rubber mm_tyre!
    if norm_rim and norm_tyre:
        rim_p, rim_n, rim_uv, rim_i, rim_atlas = pack_bucket_and_atlas(
            norm_rim, mat_images, atlas_size=min(512, max_tex_dim), max_verts=16000, fallback_rgba=(180, 184, 190, 255)
        )
        ty_p, ty_n, ty_uv, ty_i, tyre_atlas = pack_bucket_and_atlas(
            norm_tyre, mat_images, atlas_size=min(512, max_tex_dim), max_verts=10000, fallback_rgba=(32, 34, 36, 255)
        )
        ws = min(512, max_tex_dim)
        wheel_atlas = Image.new("RGB", (ws, ws), (32, 34, 36))
        wheel_atlas.paste(rim_atlas.convert("RGB").resize((ws, ws // 2), Image.Resampling.LANCZOS), (0, 0))
        wheel_atlas.paste(tyre_atlas.convert("RGB").resize((ws, ws // 2), Image.Resampling.LANCZOS), (0, ws // 2))
        rim_uv = rim_uv.copy(); rim_uv[:, 1] = np.clip(rim_uv[:, 1], 0.01, 0.99) * 0.48 + 0.01
        ty_uv = ty_uv.copy(); ty_uv[:, 1] = np.clip(ty_uv[:, 1], 0.01, 0.99) * 0.48 + 0.51
        wh_p, wh_n, wh_uv, wh_i = rim_p, rim_n, rim_uv, rim_i
    elif norm_rim:
        wh_p, wh_n, wh_uv, wh_i, wheel_atlas = pack_bucket_and_atlas(
            norm_rim, mat_images, atlas_size=min(512, max_tex_dim), max_verts=18000, fallback_rgba=(180, 184, 190, 255)
        )
        ty_p, ty_n, ty_uv, ty_i = _make_fallback_wheel_mesh(fl_radius * w_scale_yz, fl_width, is_tyre=True)
    elif norm_tyre:
        ty_p, ty_n, ty_uv, ty_i, wheel_atlas = pack_bucket_and_atlas(
            norm_tyre, mat_images, atlas_size=min(512, max_tex_dim), max_verts=14000, fallback_rgba=(32, 34, 36, 255)
        )
        wh_p, wh_n, wh_uv, wh_i = _make_fallback_wheel_mesh(fl_radius * w_scale_yz, fl_width, is_tyre=False)
    else:
        wh_p, wh_n, wh_uv, wh_i = _make_fallback_wheel_mesh(fl_radius * w_scale_yz, fl_width, is_tyre=False)
        ty_p, ty_n, ty_uv, ty_i = _make_fallback_wheel_mesh(fl_radius * w_scale_yz, fl_width, is_tyre=True)
        wheel_atlas = Image.new("RGBA", (256, 256), (44, 46, 50, 255))

    if norm_rotor:
        rot_p, rot_n, rot_uv, rot_i, _ = pack_bucket_and_atlas(norm_rotor, mat_images, atlas_size=256, max_verts=4000)
    else:
        rot_r = max(0.08, fl_radius * w_scale_yz * 0.56)
        rot_p, rot_n, rot_uv, rot_i = _make_fallback_wheel_mesh(rot_r, 0.03, is_tyre=False)
        rot_p[:, 0] += fl_width * 0.45

    if norm_caliper:
        cp_p, cp_n, cp_uv, cp_i, _ = pack_bucket_and_atlas(norm_caliper, mat_images, atlas_size=256, max_verts=2500)
    else:
        cp_p, cp_n, cp_uv, cp_i = _make_fallback_caliper_mesh(
            radius=max(0.08, fl_radius * w_scale_yz * 0.56),
            x_inboard=fl_width * 0.46,
        )

    # Build exterior LOD_A..E mesh specs (mat_index matches m3g.VEHICLE_EXT_MATERIALS).
    # For LOD_A & LOD_B, split high-poly AC buckets losslessly across RR3's recognized stock
    # intact donor slots (<=25,000 verts/slot) so 76k+ vert Le Mans / GT3 bodywork preserves
    # 100.0% of its original vertex positions, smooth normals, and crisp decal UVs!
    def _emit_split_slots(
        specs: list[m3g.M3gMeshSpec],
        slot_names: list[str],
        mat_id: int,
        pp: np.ndarray,
        nn: np.ndarray,
        uu: np.ndarray,
        ii: np.ndarray,
        per_slot_max: int = 25000,
    ) -> None:
        if len(ii) < 3:
            return
        max_total = per_slot_max * len(slot_names)
        if len(pp) > max_total:
            pp, nn, uu, ii = cluster_decimate_mesh(pp, nn, uu, ii, max_verts=max(2000, max_total - 2000))
        if len(ii) < 3:
            return
        chunks = m3g.split_mesh_spec(m3g.M3gMeshSpec(slot_names[0], mat_id, pp, nn, uu, ii), max_verts=per_slot_max)
        for ci, ch in enumerate(chunks):
            ch.name = slot_names[ci] if ci < len(slot_names) else f"{slot_names[0]}_p{ci}"
            specs.append(ch)

    def build_lod_ext_meshes(lod_prefix: str, vert_scale: float = 1.0) -> list[m3g.M3gMeshSpec]:
        specs: list[m3g.M3gMeshSpec] = []
        if vert_scale >= 0.99:
            # LOD_A: 100% lossless multi-slot emission across stock donor intact slots
            _emit_split_slots(
                specs,
                [
                    f"{lod_prefix}_BODY_mm_ext",
                    f"{lod_prefix}_HOOD_mm_ext",
                    f"{lod_prefix}_BOOT_mm_ext",
                    f"{lod_prefix}_DOOR_LEFT_mm_ext",
                    f"{lod_prefix}_DOOR_RIGHT_mm_ext",
                    f"{lod_prefix}_FRONTBUMPER_mm_ext",
                    f"{lod_prefix}_REARBUMPER_mm_ext",
                    f"{lod_prefix}_MIRROR_LEFT_mm_ext",
                    f"{lod_prefix}_MIRROR_RIGHT_mm_ext",
                ],
                0, ext_p, ext_n, ext_uv, ext_i, per_slot_max=25000,
            )
            _emit_split_slots(
                specs,
                [
                    f"{lod_prefix}_BODY_mm_misc",
                    f"{lod_prefix}_CHASSIS_mm_misc",
                    f"{lod_prefix}_HOOD_mm_misc",
                    f"{lod_prefix}_BOOT_mm_misc",
                    f"{lod_prefix}_DOOR_LEFT_mm_misc",
                    f"{lod_prefix}_DOOR_RIGHT_mm_misc",
                    f"{lod_prefix}_FRONTBUMPER_mm_misc",
                    f"{lod_prefix}_REARBUMPER_mm_misc",
                    f"{lod_prefix}_EXHAUST_mm_misc",
                ],
                6, misc_p, misc_n, misc_uv, misc_i, per_slot_max=25000,
            )
            _emit_split_slots(
                specs,
                [
                    f"{lod_prefix}_BODY_mm_lights",
                    f"{lod_prefix}_BOOT_mm_lights",
                    f"{lod_prefix}_TAILLIGHT_LENS_LEFT_mm_lights",
                    f"{lod_prefix}_TAILLIGHT_LENS_RIGHT_mm_lights",
                ],
                11, light_p, light_n, light_uv, light_i, per_slot_max=25000,
            )
            if len(brk_l_i) >= 3:
                specs.append(m3g.M3gMeshSpec(f"{lod_prefix}_BRAKES_LEFT_mm_lights", 11, brk_l_p, brk_l_n, brk_l_uv, brk_l_i))
            if len(brk_r_i) >= 3:
                specs.append(m3g.M3gMeshSpec(f"{lod_prefix}_BRAKES_RIGHT_mm_lights", 11, brk_r_p, brk_r_n, brk_r_uv, brk_r_i))
            if len(brk_c_i) >= 3:
                specs.append(m3g.M3gMeshSpec(f"{lod_prefix}_BRAKES_BOOT_mm_lights", 11, brk_c_p, brk_c_n, brk_c_uv, brk_c_i))
            _emit_split_slots(
                specs,
                [
                    f"{lod_prefix}_GLASS_FRONT_mm_windows",
                    f"{lod_prefix}_GLASS_REAR_mm_windows",
                    f"{lod_prefix}_GLASS_LEFT_mm_windows",
                    f"{lod_prefix}_GLASS_RIGHT_mm_windows",
                    f"{lod_prefix}_GLASS_LEFT_QUARTER_mm_windows",
                    f"{lod_prefix}_GLASS_RIGHT_QUARTER_mm_windows",
                ],
                10, win_p, win_n, win_uv, win_i, per_slot_max=25000,
            )
            _emit_split_slots(
                specs,
                [
                    f"{lod_prefix}_INTERIOR_mm_cab",
                    f"{lod_prefix}_DOOR_LEFT_mm_cab",
                    f"{lod_prefix}_DOOR_RIGHT_mm_cab",
                ],
                3, cab_p, cab_n, cab_uv, cab_i, per_slot_max=25000,
            )
            return specs

        if lod_prefix == "LOD_B":
            # Keep LOD_B crisp too (RR3 chase/orbit camera can pick LOD_B on some tracks)
            _emit_split_slots(
                specs,
                [
                    "LOD_B_BODY_mm_ext",
                    "LOD_B_HOOD_mm_ext",
                    "LOD_B_BOOT_mm_ext",
                    "LOD_B_DOOR_LEFT_mm_ext",
                    "LOD_B_DOOR_RIGHT_mm_ext",
                    "LOD_B_FRONTBUMPER_mm_ext",
                    "LOD_B_REARBUMPER_mm_ext",
                ],
                0, ext_p, ext_n, ext_uv, ext_i, per_slot_max=25000,
            )
            _emit_split_slots(
                specs,
                ["LOD_B_BODY_mm_misc", "LOD_B_CHASSIS_mm_misc"],
                6, misc_p, misc_n, misc_uv, misc_i, per_slot_max=22000,
            )
            _emit_split_slots(
                specs,
                ["LOD_B_BODY_mm_lights", "LOD_B_BOOT_mm_lights"],
                11, light_p, light_n, light_uv, light_i, per_slot_max=20000,
            )
            if len(brk_l_i) >= 3:
                specs.append(m3g.M3gMeshSpec("LOD_B_BRAKES_LEFT_mm_lights", 11, brk_l_p, brk_l_n, brk_l_uv, brk_l_i))
            if len(brk_r_i) >= 3:
                specs.append(m3g.M3gMeshSpec("LOD_B_BRAKES_RIGHT_mm_lights", 11, brk_r_p, brk_r_n, brk_r_uv, brk_r_i))
            if len(brk_c_i) >= 3:
                specs.append(m3g.M3gMeshSpec("LOD_B_BRAKES_BOOT_mm_lights", 11, brk_c_p, brk_c_n, brk_c_uv, brk_c_i))
            _emit_split_slots(
                specs,
                ["LOD_B_GLASS_FRONT_mm_windows", "LOD_B_GLASS_REAR_mm_windows"],
                10, win_p, win_n, win_uv, win_i, per_slot_max=16000,
            )
            _emit_split_slots(
                specs,
                ["LOD_B_INTERIOR_mm_cab"],
                3, cab_p, cab_n, cab_uv, cab_i, per_slot_max=18000,
            )
            return specs

        items = [
            (f"{lod_prefix}_BODY_mm_ext", 0, ext_p, ext_n, ext_uv, ext_i, int(24000 * vert_scale)),
            (f"{lod_prefix}_BODY_mm_misc", 6, misc_p, misc_n, misc_uv, misc_i, int(18000 * vert_scale)),
            (f"{lod_prefix}_BODY_mm_lights", 11, light_p, light_n, light_uv, light_i, int(10000 * vert_scale)),
            (f"{lod_prefix}_GLASS_FRONT_mm_windows", 10, win_p, win_n, win_uv, win_i, int(8000 * vert_scale)),
            (f"{lod_prefix}_INTERIOR_mm_cab", 3, cab_p, cab_n, cab_uv, cab_i, int(10000 * vert_scale)),
        ]
        for mname, mid, pp, nn, uu, ii, mv in items:
            if len(ii) < 3:
                continue
            if len(pp) > mv:
                pp, nn, uu, ii = cluster_decimate_mesh(pp, nn, uu, ii, max_verts=max(600, mv))
            if len(ii) >= 3:
                specs.append(m3g.M3gMeshSpec(mname, mid, pp, nn, uu, ii))
        return specs

    lod_a_specs = build_lod_ext_meshes("LOD_A", 1.0)
    lod_b_specs = build_lod_ext_meshes("LOD_B", 0.65)
    lod_c_specs = build_lod_ext_meshes("LOD_C", 0.40)
    lod_d_specs = build_lod_ext_meshes("LOD_D", 0.25)
    lod_e_specs = build_lod_ext_meshes("LOD_E", 0.15)
    lod_f_specs = build_lod_ext_meshes("LOD_F", 0.12)
    # Stock Silvia S15 _g.m3g contains LOD_G_BODY_mm_ext only; proper LOD_F / LOD_G prefixes prevent
    # player & opponent cars from vanishing completely whenever RR3 selects LOD_F or LOD_G!
    lod_g_specs: list[m3g.M3gMeshSpec] = []
    if len(ext_i) >= 3:
        gp_g, gn_g, guv_g, gi_g = cluster_decimate_mesh(ext_p, ext_n, ext_uv, ext_i, max_verts=2400) if len(ext_p) > 2400 else (ext_p, ext_n, ext_uv, ext_i)
        if len(gi_g) >= 3:
            lod_g_specs.append(m3g.M3gMeshSpec("LOD_G_BODY_mm_ext", 0, gp_g, gn_g, guv_g, gi_g))
    if not lod_g_specs:
        lod_g_specs = build_lod_ext_meshes("LOD_G", 0.10)

    m3g_a = m3g.build_vehicle_m3g(lod_a_specs, m3g.VEHICLE_EXT_MATERIALS, num_uv_sets=1)
    m3g_b = m3g.build_vehicle_m3g(lod_b_specs, m3g.VEHICLE_EXT_MATERIALS, num_uv_sets=1)
    m3g_c = m3g.build_vehicle_m3g(lod_c_specs, m3g.VEHICLE_EXT_MATERIALS, num_uv_sets=1)
    m3g_d = m3g.build_vehicle_m3g(lod_d_specs, m3g.VEHICLE_EXT_MATERIALS, num_uv_sets=1)
    m3g_e = m3g.build_vehicle_m3g(lod_e_specs, m3g.VEHICLE_EXT_MATERIALS, num_uv_sets=1)
    m3g_f = m3g.build_vehicle_m3g(lod_f_specs, m3g.VEHICLE_EXT_MATERIALS, num_uv_sets=1)
    m3g_g = m3g.build_vehicle_m3g(lod_g_specs, m3g.VEHICLE_EXT_MATERIALS, num_uv_sets=1)

    # Compute exact 3D light centroids from actual AC headlight & brake-light geometry
    car_len_front = float(bmin[2])
    car_len_rear = float(bmax[2])
    car_half_w = max(abs(float(bmin[0])), abs(float(bmax[0])), 0.85)
    car_h = max(float(bmax[1]), 1.05)

    def _light_centroid(sms: list[SubMeshData], side: str, fallback: tuple[float, float, float], is_rear: bool = True) -> tuple[float, float, float]:
        pts = []
        z_rear_cut = max(car_len_rear - 0.65, car_len_rear * 0.62)
        z_front_cut = min(car_len_front + 0.65, car_len_front * 0.62)
        for sm in sms:
            if len(sm.positions) == 0:
                continue
            p = sm.positions
            zm = (p[:, 2] >= z_rear_cut) if is_rear else (p[:, 2] <= z_front_cut)
            ym = (p[:, 1] >= 0.22) & (p[:, 1] <= car_h * 0.96)
            if side == "left":
                m = zm & ym & (p[:, 0] < -0.14)
            elif side == "right":
                m = zm & ym & (p[:, 0] > 0.14)
            else:
                m = zm & ym & (np.abs(p[:, 0]) <= 0.25)
            if np.any(m):
                pts.append(p[m])
        if not pts:
            return fallback
        all_p = np.vstack(pts)
        z_surf = float(np.percentile(all_p[:, 2], 85)) + 0.015 if is_rear else float(np.percentile(all_p[:, 2], 15)) - 0.015
        return (float(np.median(all_p[:, 0])), float(np.median(all_p[:, 1])), z_surf)

    pt_hl_l = _light_centroid(headlight_sms, "left", (-car_half_w * 0.72, car_h * 0.48, car_len_front * 0.94), is_rear=False)
    pt_hl_r = _light_centroid(headlight_sms, "right", (car_half_w * 0.72, car_h * 0.48, car_len_front * 0.94), is_rear=False)
    pt_bl_l = _light_centroid(brake_sms, "left", (-car_half_w * 0.68, car_h * 0.56, car_len_rear * 0.96), is_rear=True)
    pt_bl_r = _light_centroid(brake_sms, "right", (car_half_w * 0.68, car_h * 0.56, car_len_rear * 0.96), is_rear=True)
    # Enforce clean left-right symmetry on taillight & headlight flare points
    _bx = 0.5 * (abs(pt_bl_l[0]) + abs(pt_bl_r[0]))
    _by = 0.5 * (pt_bl_l[1] + pt_bl_r[1])
    _bz = float(np.clip(max(pt_bl_l[2], pt_bl_r[2]), car_len_rear - 0.42, car_len_rear + 0.04))
    pt_bl_l = (-_bx, _by, _bz)
    pt_bl_r = (+_bx, _by, _bz)
    pt_bl_c = _light_centroid(brake_sms, "center", (0.0, min(car_h * 0.80, _by + 0.16), _bz - 0.03), is_rear=True)

    # Build _shared.m3g (wheels LOD_A..E, matte tyres LOD_A..E, rotors, calipers, light glows, bonnetcam hood)
    shared_specs: list[m3g.M3gMeshSpec] = []
    # Stamp a tiny matte charcoal patch in bottom-right corner of misc_atlas for bonnet cowl seal apron
    mw_a, mh_a = misc_atlas.size
    ImageDraw.Draw(misc_atlas).rectangle([mw_a - 16, mh_a - 16, mw_a, mh_a], fill=(20, 22, 26))
    cowl_uv_pt = np.array([1.0 - 8.0 / mw_a, 1.0 - 8.0 / mh_a], dtype=np.float32)

    if len(ext_i) >= 3 or len(misc_i) >= 3:
        # Stock Silvia S15 Bonnet Camera (camTweaks id=114, cam=3): (0.0, +1.085m, -0.637m), pitch -2.44 deg.
        # Stock Silvia S15 _shared.m3g ground truth:
        #   LOD_A_BONNETCAM_HOOD_mm_ext : Y=[+0.60..+0.85], Z=[-2.06..-0.76], ndcY(48deg)=[-0.92..-0.61]
        #   LOD_A_BONNETCAM_BODY_mm_ext : Y=[+0.58..+0.83], Z=[-1.87..-0.66], ndcY(48deg)=[-0.98..-0.68]
        #   LOD_A_BONNETCAM_BODY_mm_misc: Y=[+0.57..+0.89], Z=[-2.06..-0.69], ndcY(48deg)=[-1.00..-0.68]
        # Calibrate EVERY car's intact hood/nose directly onto Stock S15's exact Y/Z envelope (Y_top <= 0.89m,
        # Z_rear <= -0.66m, Z_front <= -1.70m, p95_ndc_y ≈ -0.62) WITHOUT ever slicing holes inside the hood!
        _bon_ang = math.radians(2.44)
        _bon_c, _bon_s = math.cos(_bon_ang), math.sin(_bon_ang)
        _bon_tan_y = math.tan(math.radians(24.0))
        _bon_tan_x = _bon_tan_y * (16.0 / 9.0)

        def _bonnet_ndc(pts_arr: np.ndarray) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
            rx = pts_arr[:, 0]
            ry = pts_arr[:, 1] - np.float32(1.085)
            rz = pts_arr[:, 2] - np.float32(-0.637)
            zf = -rz * np.float32(_bon_c) - ry * np.float32(_bon_s)
            yu = ry * np.float32(_bon_c) - rz * np.float32(_bon_s)
            zf_safe = np.maximum(zf, np.float32(1e-3))
            ndc_y = yu / (zf_safe * np.float32(_bon_tan_y))
            ndc_x = rx / (zf_safe * np.float32(_bon_tan_x))
            return zf, ndc_x, ndc_y

        z_cowl_cut = min(-0.42, float(sw_pivot[2]) - 0.18)
        is_tall_cabover = float(bmax[1]) > 2.15
        # Beltline ceiling strictly excludes tall bus/truck roofs & LMH forward canopies,
        # while generously keeping tall SUV/MPV hoods (X5M, Alphard, Wuling, Police Explorer)!
        y_belt_ceil = (
            min(float(sw_pivot[1]) + 0.12, float(bmax[1]) * 0.65)
            if is_tall_cabover
            else min(float(sw_pivot[1]) + 0.26, float(bmax[1]) * 0.78)
        )
        y_belt_ceil = max(y_belt_ceil, 0.42)

        def _upward_hood_pts_and_area(
            pp: np.ndarray, ii: np.ndarray, z_lim: float, y_lim: float, y_min: float = 0.28
        ) -> tuple[np.ndarray, float]:
            if len(ii) < 3 or len(pp) == 0:
                return np.zeros((0, 3), dtype=np.float32), 0.0
            tr = ii.reshape(-1, 3)
            p0, p1, p2 = pp[tr[:, 0]], pp[tr[:, 1]], pp[tr[:, 2]]
            cen = (p0 + p1 + p2) * np.float32(1.0 / 3.0)
            fn = np.cross(p1 - p0, p2 - p0)
            flen = np.linalg.norm(fn, axis=1)
            safe_len = np.maximum(flen, np.float32(1e-9))
            up_cos = fn[:, 1] / safe_len
            m = (
                (cen[:, 2] < z_lim)
                & (np.abs(cen[:, 0]) < 0.74)
                & (cen[:, 1] > y_min)
                & (cen[:, 1] < y_lim)
                & (up_cos > 0.45)
                & (flen > 1e-6)
            )
            if not np.any(m):
                return np.zeros((0, 3), dtype=np.float32), 0.0
            return cen[m].astype(np.float32), float(0.5 * flen[m].sum())

        def _collect_hood_ref(z_lim: float, y_lim: float, include_misc: bool = False) -> np.ndarray:
            clouds = []
            if len(ext_p) > 0:
                m_e = (ext_p[:, 2] < z_lim) & (np.abs(ext_p[:, 0]) < 0.78) & (ext_p[:, 1] > 0.12) & (ext_p[:, 1] < y_lim)
                if np.any(m_e):
                    clouds.append(ext_p[m_e])
            if include_misc and len(misc_p) > 0:
                m_m = (misc_p[:, 2] < z_lim) & (np.abs(misc_p[:, 0]) < 0.78) & (misc_p[:, 1] > 0.12) & (misc_p[:, 1] < y_lim)
                if np.any(m_m):
                    clouds.append(misc_p[m_m])
            return np.vstack(clouds) if clouds else np.zeros((0, 3), dtype=np.float32)

        _ext_up_pts, _ext_up_area = _upward_hood_pts_and_area(
            ext_p, ext_i, z_cowl_cut, y_belt_ceil,
            y_min=(max(0.55, float(sw_pivot[1]) - 0.55) if is_tall_cabover else 0.30),
        )
        _misc_up_pts, _misc_up_area = _upward_hood_pts_and_area(
            misc_p, misc_i, z_cowl_cut, y_belt_ceil,
            y_min=(max(0.55, float(sw_pivot[1]) - 0.55) if is_tall_cabover else 0.30),
        )
        # Prefer ext upward-facing hood; fall back to misc upward-facing carbon/painted hood if ext only has a bumper lip!
        use_misc_as_hood_src = (not is_tall_cabover) and (_ext_up_area < 0.45) and (_misc_up_area >= 0.45)
        if use_misc_as_hood_src:
            hood_ref_pts = _misc_up_pts
        elif len(_ext_up_pts) >= 24 and _ext_up_area >= 0.40:
            hood_ref_pts = _ext_up_pts
        else:
            hood_ref_pts = _collect_hood_ref(z_cowl_cut, y_belt_ceil, include_misc=False)
            if len(hood_ref_pts) < 80:
                hood_ref_pts = _collect_hood_ref(z_cowl_cut, y_belt_ceil, include_misc=True)
            if len(hood_ref_pts) < 40:
                z_cowl_cut = max(z_cowl_cut, min(-0.15, float(sw_pivot[2]) + 0.08))
                hood_ref_pts = _collect_hood_ref(z_cowl_cut, max(y_belt_ceil, float(bmax[1]) * 0.78), include_misc=True)

        if len(hood_ref_pts) >= 16:
            hood_top_y = float(np.percentile(hood_ref_pts[:, 1], 92))
            hood_rear_z = float(np.percentile(hood_ref_pts[:, 2], 95))
            hood_front_z = float(np.percentile(hood_ref_pts[:, 2], 5))
        else:
            hood_top_y = min(0.86, float(bmax[1]) * 0.62)
            hood_rear_z = -0.76
            hood_front_z = float(bmin[2])

        # Align hood Z strictly IN FRONT of camera lens (-0.637m) matching Stock S15 Z=[-2.06..-0.76]:
        # - Rear cowl aligns near -0.70m (NEVER pulled behind the camera lens at -0.637m!)
        # - Short-nose WRC/TCR hatchbacks, karts & motorcycles keep nose tip <= -1.68m so hood fills lower third cleanly!
        dz_bonnet = float(np.clip(-0.70 - hood_rear_z, -0.35, 0.35))
        if hood_front_z + dz_bonnet > -1.68:
            dz_bonnet = float(np.clip(-1.68 - hood_front_z, -0.85, 0.25))
        # For cab-over buses/trucks whose front overhang sits at -3..-6m, pull nose into [-2.15..-0.75]!
        if is_tall_cabover and (hood_front_z + dz_bonnet < -2.35):
            dz_bonnet = float(np.clip(-0.72 - hood_rear_z, -0.50, 4.80))
        y_hood_ceil = min(hood_top_y + 0.10, y_belt_ceil + 0.06)

        # Solve dy_bonnet so p95 projected ndc_y of the intact forward hood matches Stock S15 (-0.62),
        # while strictly capping the shifted hood top at Y <= 0.89m (19.5cm below the 1.085m camera lens!)
        # so the camera NEVER skims inside the hood cavity and NEVER slices open the hood surface!
        dy_max_safe = 0.89 - hood_top_y
        dy_bonnet = float(np.clip(0.86 - hood_top_y, -1.80, dy_max_safe))
        if len(hood_ref_pts) >= 16:
            _probe = hood_ref_pts[hood_ref_pts[:, 1] <= y_hood_ceil].copy()
            if len(_probe) < 16:
                _probe = hood_ref_pts.copy()
            _probe[:, 2] += np.float32(dz_bonnet)
            _probe_fwd = _probe[_probe[:, 2] < -0.92]
            if len(_probe_fwd) >= 12:
                _lo, _hi = -2.20, dy_max_safe
                if _lo < _hi:
                    for _ in range(20):
                        _mid = 0.5 * (_lo + _hi)
                        _tmp = _probe_fwd.copy()
                        _tmp[:, 1] += np.float32(_mid)
                        _zf, _nx, _ny = _bonnet_ndc(_tmp)
                        _ok = (_zf > 0.25) & (np.abs(_nx) <= 1.0)
                        _val = float(np.percentile(_ny[_ok], 95)) if int(np.sum(_ok)) >= 8 else float(np.percentile(_ny, 95))
                        if _val < -0.60:
                            _lo = _mid
                        else:
                            _hi = _mid
                    dy_bonnet = min(0.5 * (_lo + _hi), dy_max_safe)
            # Steep-sloped nose guard (e.g. Porsche 917/30, Mini Cooper R53): if rear cowl hit dy_max_safe=0.89m
            # while the sloped forward nose still projects below -0.78, push nose slightly forward into Stock S15's
            # Z=-2.05m sweet spot and allow up to 0.945m (still 14cm below lens & well under 0.99m clip)!
            _chk = _probe_fwd.copy()
            _chk[:, 1] += np.float32(dy_bonnet)
            _zf_c, _nx_c, _ny_c = _bonnet_ndc(_chk)
            _ok_c = (_zf_c > 0.20) & (np.abs(_nx_c) <= 1.0)
            _top_c = float(_ny_c[_ok_c].max()) if np.any(_ok_c) else -9.0
            if _top_c < -0.78:
                _extra_dz = float(np.clip(-2.12 - (hood_front_z + dz_bonnet), -0.45, 0.0))
                dz_bonnet += _extra_dz
                _probe2 = hood_ref_pts[hood_ref_pts[:, 1] <= y_hood_ceil].copy()
                if len(_probe2) < 16:
                    _probe2 = hood_ref_pts.copy()
                _probe2[:, 2] += np.float32(dz_bonnet)
                _probe2_fwd = _probe2[_probe2[:, 2] < -0.85]
                if len(_probe2_fwd) >= 12:
                    _lo2, _hi2 = dy_bonnet, 0.955 - hood_top_y
                    if _lo2 < _hi2:
                        for _ in range(16):
                            _mid2 = 0.5 * (_lo2 + _hi2)
                            _tmp2 = _probe2_fwd.copy()
                            _tmp2[:, 1] += np.float32(_mid2)
                            _zf2, _nx2, _ny2 = _bonnet_ndc(_tmp2)
                            _ok2 = (_zf2 > 0.20) & (np.abs(_nx2) <= 1.0)
                            _val2 = float(np.percentile(_ny2[_ok2], 98)) if int(np.sum(_ok2)) >= 8 else float(np.percentile(_ny2, 98))
                            if _val2 < -0.68:
                                _lo2 = _mid2
                            else:
                                _hi2 = _mid2
                        dy_bonnet = 0.5 * (_lo2 + _hi2)

        def _extract_bonnet_part(
            pp: np.ndarray, nn: np.ndarray, uu: np.ndarray, ii: np.ndarray, max_v: int, x_mode: str = "all", y_floor: float = -10.0
        ) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
            if len(ii) < 3:
                return pp[:0], nn[:0], uu[:0], np.zeros(0, dtype=np.uint32)
            tr = ii.reshape(-1, 3)
            zc = pp[tr, 2].mean(axis=1)
            yc = pp[tr, 1].mean(axis=1)
            xc = pp[tr, 0].mean(axis=1)
            # Exclude triangles behind the cowl cut (shifted Z > -0.66m) and above y_hood_ceil (A-pillars/roof!)
            z_cut_raw = min(z_cowl_cut + 0.10, -0.66 - dz_bonnet)
            y_ceil_eff = (hood_top_y + 0.06) if is_tall_cabover else max(y_hood_ceil, min(float(bmax[1]) * 0.76, hood_top_y + 0.18))
            m = (zc < z_cut_raw) & (yc <= y_ceil_eff) & (yc >= y_floor)
            if x_mode == "center":
                m = m & (np.abs(xc) <= 0.68)
            elif x_mode == "sides":
                m = m & (np.abs(xc) > 0.68)
            if not np.any(m):
                return pp[:0], nn[:0], uu[:0], np.zeros(0, dtype=np.uint32)
            ft = tr[m].reshape(-1)
            op, on, ouv, oi = cluster_decimate_mesh(
                pp, nn, uu, ft, max_verts=max_v,
                max_stretch_ratio=0.0, max_cell=0.0, allow_area_prune=False,
            )
            if len(oi) < 3:
                return pp[:0], nn[:0], uu[:0], np.zeros(0, dtype=np.uint32)
            op = op.copy()
            op[:, 1] += np.float32(dy_bonnet)
            op[:, 2] += np.float32(dz_bonnet)
            # Only drop truly stray roof/windshield-frame overhangs (max_y > 0.99m, well above the 0.89m hood top!)
            # so the painted hood surface itself is NEVER sliced or punctured!
            _otr = oi.reshape(-1, 3)
            _tri_ymax = op[_otr, 1].max(axis=1)
            _keep = _tri_ymax <= 0.99
            if not np.any(_keep):
                return pp[:0], nn[:0], uu[:0], np.zeros(0, dtype=np.uint32)
            if not np.all(_keep):
                _kidx = _otr[_keep].reshape(-1)
                _u, _inv = np.unique(_kidx, return_inverse=True)
                op, on, ouv, oi = op[_u], on[_u], ouv[_u], _inv.astype(np.uint32)
            return op, on, ouv, oi

        # Emit NON-OVERLAPPING hood + fenders (zero Z-fighting!)
        # Focus center hood floor near hood_top_y - 0.58 so dense lower grilles/bumpers NEVER starve the hood!
        _hood_y_floor = max(0.28, hood_top_y - 0.58) if (len(_ext_up_pts) >= 24 or use_misc_as_hood_src) else -10.0
        bh_p, bh_n, bh_uv, bh_i = _extract_bonnet_part(ext_p, ext_n, ext_uv, ext_i, 12000, "center", y_floor=_hood_y_floor)
        bs_p, bs_n, bs_uv, bs_i = _extract_bonnet_part(ext_p, ext_n, ext_uv, ext_i, 10000, "sides", y_floor=_hood_y_floor)
        # If center hood was missing/tiny (e.g. Evo/AE86 carbon hood in mm_misc!), pull mm_misc upward hood into stock-named slot!
        bmh_p, bmh_n, bmh_uv, bmh_i = (
            _extract_bonnet_part(misc_p, misc_n, misc_uv, misc_i, 12000, "center", y_floor=_hood_y_floor)
            if use_misc_as_hood_src
            else (misc_p[:0], misc_n[:0], misc_uv[:0], np.zeros(0, dtype=np.uint32))
        )
        # Guard against sunken/invisible hoods (e.g. SUVs/MPVs/vans/trucks where dy_bonnet plunged the nose
        # below the 1.085m bonnet frustum: alphard 0.70m, x5m 0.73m, rs6 0.77m, maz 0.47m, bk_bus 0.01m!):
        _hood_lift = 0.0
        if use_misc_as_hood_src and len(bmh_i) >= 30:
            _ref_bh = bmh_p
        elif len(bh_i) >= 30:
            _ref_bh = bh_p
        else:
            _ref_bh = bs_p
        if len(_ref_bh) >= 30:
            _mid_band = _ref_bh[(_ref_bh[:, 2] >= -2.15) & (_ref_bh[:, 2] <= -0.68)]
            if len(_mid_band) < 12:
                _mid_band = _ref_bh
            _cur_htop = float(np.percentile(_mid_band[:, 1], 95))
            if _cur_htop < 0.84:
                _target_htop = 0.865 if not is_tall_cabover else 0.835
                _hood_lift = float(np.clip(_target_htop - _cur_htop, 0.0, 1.35))
                if len(bh_i) >= 3:
                    bh_p = bh_p.copy(); bh_p[:, 1] += np.float32(_hood_lift)
                if len(bs_i) >= 3:
                    bs_p = bs_p.copy(); bs_p[:, 1] += np.float32(_hood_lift)
                if len(bmh_i) >= 3:
                    bmh_p = bmh_p.copy(); bmh_p[:, 1] += np.float32(_hood_lift)
        if len(bh_i) >= 3:
            shared_specs.append(m3g.M3gMeshSpec("LOD_A_BONNETCAM_HOOD_mm_ext", 0, bh_p, bh_n, bh_uv, bh_i))
        if len(bs_i) >= 3:
            shared_specs.append(m3g.M3gMeshSpec("LOD_A_BONNETCAM_BODY_mm_ext", 0, bs_p, bs_n, bs_uv, bs_i))
            shared_specs.append(m3g.M3gMeshSpec("LOD_B_BONNETCAM_BODY_mm_ext", 0, bs_p, bs_n, bs_uv, bs_i))
        elif len(bh_i) >= 3:
            shared_specs.append(m3g.M3gMeshSpec("LOD_A_BONNETCAM_BODY_mm_ext", 0, bh_p, bh_n, bh_uv, bh_i))
            shared_specs.append(m3g.M3gMeshSpec("LOD_B_BONNETCAM_BODY_mm_ext", 0, bh_p, bh_n, bh_uv, bh_i))

        # Emit BONNETCAM upper misc (wipers/hood vents/carbon nose!) + recessed rear cowl seal ONLY
        # (NEVER project a flat dark tabletop forward over sloped SUV/supercar hoods or cab-over truck noses!)
        _misc_y_floor = -10.0 if (len(bh_i) < 60 and len(bs_i) < 60 and len(bmh_i) < 60) else (hood_top_y - 0.16)
        bm_p, bm_n, bm_uv, bm_i = (
            (misc_p[:0], misc_n[:0], misc_uv[:0], np.zeros(0, dtype=np.uint32))
            if is_tall_cabover
            else _extract_bonnet_part(misc_p, misc_n, misc_uv, misc_i, 10000, ("sides" if use_misc_as_hood_src else "all"), y_floor=_misc_y_floor)
        )
        if len(bmh_i) >= 3:
            if len(bm_i) >= 3:
                _v0_bh = len(bm_p)
                bm_p = np.vstack([bm_p, bmh_p])
                bm_n = np.vstack([bm_n, bmh_n])
                bm_uv = np.vstack([bm_uv, bmh_uv])
                bm_i = np.concatenate([bm_i, bmh_i + _v0_bh])
            else:
                bm_p, bm_n, bm_uv, bm_i = bmh_p, bmh_n, bmh_uv, bmh_i
        cw_hw = min(car_half_w * 0.84, 0.86)
        # Keep seal strictly recessed in the rear wiper/cowl slot (z <= -0.45, >= -0.82) BELOW the hood surface!
        z_seal_front = max(-0.82, min(-0.62, float(hood_rear_z) + dz_bonnet - 0.08))
        z_seal_rear = -0.45
        if z_seal_front >= z_seal_rear - 0.08:
            z_seal_front = z_seal_rear - 0.22
        if len(bh_i) >= 3:
            _bh_z_rear = bh_p[bh_p[:, 2] <= -0.60, 1]
            _hood_ref_y = float(np.percentile(_bh_z_rear, 15)) if len(_bh_z_rear) >= 8 else (hood_top_y + dy_bonnet)
        else:
            _hood_ref_y = hood_top_y + dy_bonnet
        seal_y_top = float(np.clip(_hood_ref_y - 0.09, 0.42, 0.72))
        seal_y_bot = min(0.36, seal_y_top - 0.22)
        if not is_tall_cabover:
            seal_p = np.array(
                [
                    [-cw_hw, seal_y_top, z_seal_front], [cw_hw, seal_y_top, z_seal_front],
                    [cw_hw, seal_y_top, z_seal_rear], [-cw_hw, seal_y_top, z_seal_rear],
                    [-cw_hw, seal_y_bot, z_seal_rear], [cw_hw, seal_y_bot, z_seal_rear],
                ],
                dtype=np.float32,
            )
            seal_n = np.array(
                [[0, 1, 0], [0, 1, 0], [0, 0.7, 0.7], [0, 0.7, 0.7], [0, 0, 1], [0, 0, 1]],
                dtype=np.float32,
            )
            seal_uv = np.tile(cowl_uv_pt[None, :], (6, 1))
            seal_i = np.array([0, 2, 1, 0, 3, 2, 3, 5, 2, 3, 4, 5], dtype=np.uint32)
            if len(bm_i) >= 3:
                v0_m = len(bm_p)
                bm_p = np.vstack([bm_p, seal_p])
                bm_n = np.vstack([bm_n, seal_n])
                bm_uv = np.vstack([bm_uv, seal_uv])
                bm_i = np.concatenate([bm_i, seal_i + v0_m])
            else:
                bm_p, bm_n, bm_uv, bm_i = seal_p, seal_n, seal_uv, seal_i
        if len(bm_i) >= 3:
            shared_specs.append(m3g.M3gMeshSpec("LOD_A_BONNETCAM_BODY_mm_misc", 6, bm_p, bm_n, bm_uv, bm_i))

        bl_p, bl_n, bl_uv, bl_i = _extract_bonnet_part(light_p, light_n, light_uv, light_i, 6000, "all")
        if len(bl_i) >= 3:
            if _hood_lift > 0.0:
                bl_p = bl_p.copy(); bl_p[:, 1] += np.float32(_hood_lift)
            shared_specs.append(m3g.M3gMeshSpec("LOD_A_BONNETCAM_BODY_mm_lights", 11, bl_p, bl_n, bl_uv, bl_i))

    # Additive Headlight & Taillight Ground Light Pools (material 9 = Vehicle Exterior_mm_headlight_glow)
    # Match stock Silvia S15 horizontal asphalt pools at Y=+0.028m using exact UV quadrants of
    # car_headlight_glow_white.dxt.dds.z (NEVER floating vertical full-UV [0..1] billboards!).
    _hl_w_out = min(3.85, car_half_w * 2.15 + 1.65)
    _hl_l = _make_ground_glow_quad(+0.12, -_hl_w_out, car_len_front + 0.12, car_len_front - 4.10, 0.03, 0.495, 0.51, 0.975)
    _hl_r = _make_ground_glow_quad(-0.12, +_hl_w_out, car_len_front + 0.12, car_len_front - 4.10, 0.03, 0.495, 0.51, 0.975)
    _tl_w_out = min(2.05, car_half_w + 0.85)
    _tl_l = _make_ground_glow_quad(-0.02, -_tl_w_out, car_len_rear - 0.14, car_len_rear + 1.55, 0.505, 0.990, 0.015, 0.490)
    _tl_r = _make_ground_glow_quad(+0.02, +_tl_w_out, car_len_rear - 0.14, car_len_rear + 1.55, 0.505, 0.990, 0.015, 0.490)
    _tc_hw = min(0.76, car_half_w * 0.78)
    _tl_c = _make_ground_glow_quad(-_tc_hw, +_tc_hw, car_len_rear + 0.02, car_len_rear + 0.82, 0.03, 0.23, 0.01, 0.25)
    for gname, (gp, gn, guv, gi) in (
        ("LOD_A_LIT_HEADLIGHT_GLOW_LEFT_mm_headlight_glow", _hl_l),
        ("LOD_A_LIT_HEADLIGHT_GLOW_RIGHT_mm_headlight_glow", _hl_r),
        ("LOD_A_LIT_TAILLIGHT_GLOW_LEFT_mm_headlight_glow", _tl_l),
        ("LOD_A_LIT_TAILLIGHT_GLOW_RIGHT_mm_headlight_glow", _tl_r),
        ("LOD_A_LIT_TAILLIGHT_GLOW_CENTER_mm_headlight_glow", _tl_c),
        ("LOD_B_LIT_TAILLIGHT_GLOW_LEFT_mm_headlight_glow", _tl_l),
        ("LOD_B_LIT_TAILLIGHT_GLOW_RIGHT_mm_headlight_glow", _tl_r),
    ):
        shared_specs.append(m3g.M3gMeshSpec(gname, 9, gp, gn, guv, gi))

    # Calipers (left + mirrored right, emitted for BOTH LOD_A and LOD_B!)
    if len(cp_i) >= 3:
        cp_pr = cp_p.copy(); cp_pr[:, 0] = -cp_pr[:, 0]
        cp_nr = cp_n.copy(); cp_nr[:, 0] = -cp_nr[:, 0]
        cp_ir = cp_i.reshape(-1, 3)[:, [0, 2, 1]].reshape(-1)
        for lp_c in ("LOD_A", "LOD_B"):
            shared_specs.append(m3g.M3gMeshSpec(f"{lp_c}_BRAKE_CALIPER_FRONT_LEFT_mm_misc", 6, cp_p, cp_n, cp_uv, cp_i))
            shared_specs.append(m3g.M3gMeshSpec(f"{lp_c}_BRAKE_CALIPER_REAR_LEFT_mm_misc", 6, cp_p, cp_n, cp_uv, cp_i))
            shared_specs.append(m3g.M3gMeshSpec(f"{lp_c}_BRAKE_CALIPER_FRONT_RIGHT_mm_misc", 6, cp_pr, cp_nr, cp_uv, cp_ir))
            shared_specs.append(m3g.M3gMeshSpec(f"{lp_c}_BRAKE_CALIPER_REAR_RIGHT_mm_misc", 6, cp_pr, cp_nr, cp_uv, cp_ir))

    for lp, vlim in (("LOD_A", 14000), ("LOD_B", 7000), ("LOD_C", 3500), ("LOD_D", 2000), ("LOD_E", 1200), ("LOD_F", 800)):
        wp, wn, wuv, wi = (wh_p, wh_n, wh_uv, wh_i) if lp == "LOD_A" else cluster_decimate_mesh(wh_p, wh_n, wh_uv, wh_i, max_verts=vlim)
        if len(wi) >= 3:
            shared_specs.append(m3g.M3gMeshSpec(f"{lp}_WHEEL_mm_wheel", 7, wp, wn, wuv, wi))
            shared_specs.append(m3g.M3gMeshSpec(f"{lp}_WHEEL_BLUR_mm_wheel", 7, wp, wn, wuv, wi))
        if lp != "LOD_F" and len(ty_i) >= 3:
            tp, tn, tuv, ti = (ty_p, ty_n, ty_uv, ty_i) if lp == "LOD_A" else cluster_decimate_mesh(ty_p, ty_n, ty_uv, ty_i, max_verts=max(600, vlim // 2))
            if len(ti) >= 3:
                ty_mat_id = 5 if lp in ("LOD_A", "LOD_B", "LOD_C") else 7
                shared_specs.append(m3g.M3gMeshSpec(f"{lp}_TYRE_mm_tyre" if ty_mat_id == 5 else f"{lp}_TYRE_mm_wheel", ty_mat_id, tp, tn, tuv, ti))
        if lp in ("LOD_A", "LOD_B") and len(rot_i) >= 3:
            shared_specs.append(m3g.M3gMeshSpec(f"{lp}_ROTOR_mm_rotor", 4, rot_p, rot_n, rot_uv, rot_i))
    m3g_shared = m3g.build_vehicle_m3g(shared_specs, m3g.VEHICLE_EXT_MATERIALS, num_uv_sets=1)

    # Stock-matching tiny invisible LOD_H stub for Bumper Cam (so car body NEVER blocks Bumper Camera!)
    stub_p = np.array([[0.0, -0.02, 0.0], [0.002, -0.02, 0.0], [0.0, -0.02, 0.002]], dtype=np.float32)
    stub_n = np.array([[0.0, 1.0, 0.0]] * 3, dtype=np.float32)
    stub_uv = np.array([[0.5, 0.5], [0.5, 0.5], [0.5, 0.5]], dtype=np.float32)
    m3g_h = m3g.build_vehicle_m3g(
        [m3g.M3gMeshSpec("LOD_H_BODY_mm_ext", 0, stub_p, stub_n, stub_uv, np.array([0, 1, 2], dtype=np.uint16))],
        m3g.VEHICLE_EXT_MATERIALS,
        num_uv_sets=1,
    )

    # Build _int_a.m3g & _int_b.m3g (cockpit camera view)
    # Emit ALL stock Silvia S15 recognized interior + exterior cabin slots:
    #   LOD_A_INT_INTERIOR/BODY/DOOR_LEFT/DOOR_RIGHT_mm_int -> complete cabin (doors, roof, dash, gauges, console!)
    #   LOD_A_INT_HOOD/BODY/DOOR_LEFT/DOOR_RIGHT/MIRROR_*_mm_ext -> full exterior hood, A-pillars, roof, doors, mirrors!
    #   LOD_A_INT_GLASS_FRONT_mm_windows -> clean outward-facing front windshield ONLY (no side-window clipping!)
    #   LOD_A_INT_STEERING_WHEEL_mm_sw   -> animated steering wheel pivoted at POINT_STEERING_WHEEL
    int_specs: list[m3g.M3gMeshSpec] = []
    # Stamp a 16x16 deep matte black-charcoal patch into bottom-right of int_atlas for seamless cabin floor & lower sill seal
    # (prevents track tarmac or outer paint from EVER peeking under footwell or door pockets!)
    iw_a, ih_a = int_atlas.size
    ImageDraw.Draw(int_atlas).rectangle([iw_a - 16, ih_a - 16, iw_a, ih_a], fill=(5, 6, 7))
    floor_uv_pt = np.array([1.0 - 8.0 / iw_a, 1.0 - 8.0 / ih_a], dtype=np.float32)

    # Build a watertight deep-charcoal cabin floor & low footwell firewall for EVERY car:
    # - Closed-cabin AND Targa/Roadster/Convertible cars (e.g. Daytona SP3, MG Cyberster) get full-width
    #   floor + lower firewall + lower sills so road asphalt NEVER shows beneath the dashboard!
    # - True single-seat open-wheel Formula/F1/Kart cars (|sw_x| < 0.08 and is_open_cockpit) get a narrow
    #   monocoque footwell floor strictly inside the nose tub (never blocking front suspension/wheels!).
    is_narrow_open_wheel = is_open_cockpit and abs(float(sw_pivot[0])) < 0.10
    fz0 = max(float(bmin[2]) + 0.32, float(sw_pivot[2]) - (0.56 if is_narrow_open_wheel else 0.68))
    fz1 = float(eye_rr3[2]) + 0.56
    _ext_tub_hw = car_half_w * 0.90
    if len(ext_p) >= 24:
        _et_band = ext_p[(ext_p[:, 2] >= fz0 - 0.10) & (ext_p[:, 2] <= fz1 + 0.10)]
        if len(_et_band) >= 12:
            _ext_tub_hw = min(_ext_tub_hw, float(np.percentile(np.abs(_et_band[:, 0]), 95)) * 0.92)
    fw_x = min(0.28, car_half_w * 0.34, _ext_tub_hw) if is_narrow_open_wheel else min(_ext_tub_hw, 0.90)
    fw_x = max(0.20, fw_x)
    fy_bot = 0.08
    fy_sill = (
        max(0.20, float(sw_pivot[1]) - 0.14)
        if is_narrow_open_wheel
        else max(0.42, min(float(sw_pivot[1]) + 0.02, float(eye_rr3[1]) - 0.17))
    )
    if len(ext_p) >= 24:
        _ef_band = ext_p[(ext_p[:, 2] >= fz0 - 0.15) & (ext_p[:, 2] <= fz0 + 0.15) & (np.abs(ext_p[:, 0]) <= fw_x + 0.10)]
        if len(_ef_band) >= 8:
            _hood_cap_y = float(np.percentile(_ef_band[:, 1], 95)) - 0.06
            if _hood_cap_y >= 0.24:
                fy_sill = min(fy_sill, _hood_cap_y)
    tub_p = _cockpit_xform(
        np.array(
            [
                # Floor (0..3, normal +Y)
                [-fw_x, fy_bot, fz0], [fw_x, fy_bot, fz0], [fw_x, fy_bot, fz1], [-fw_x, fy_bot, fz1],
                # Low footwell firewall (4..7, normal +Z inward toward driver)
                [-fw_x, fy_bot, fz0], [fw_x, fy_bot, fz0], [fw_x, fy_sill + 0.02, fz0], [-fw_x, fy_sill + 0.02, fz0],
                # Left door-cavity backing liner (8..11, normal +X inward toward driver!)
                [-fw_x, fy_bot, fz0], [-fw_x, fy_bot, fz1], [-fw_x, fy_sill, fz1], [-fw_x, fy_sill, fz0],
                # Right door-cavity backing liner (12..15, normal -X inward toward driver!)
                [fw_x, fy_bot, fz1], [fw_x, fy_bot, fz0], [fw_x, fy_sill, fz0], [fw_x, fy_sill, fz1],
            ],
            dtype=np.float32,
        )
    )
    # Keep cabin floor pan cleanly above ground plane (Y >= 0.04m) without slicing up across footwell pedals!
    tub_p[:, 1] = np.maximum(tub_p[:, 1], np.float32(0.04))
    # Subtle downward-tilted floor normal prevents RR3 sky ambient lighting from turning matte floor blue-grey!
    tub_n = np.array(
        [[0.0, 0.20, 0.98]] * 4 + [[0.0, -0.25, 0.97]] * 4 + [[0.98, -0.20, 0.0]] * 4 + [[-0.98, -0.20, 0.0]] * 4,
        dtype=np.float32,
    )
    tub_uv = np.tile(floor_uv_pt[None, :], (16, 1))
    tub_uv1 = np.tile(np.array([[2.5, 0.15]], dtype=np.float32), (16, 1))  # Matte charcoal carpet/floor
    # CRITICAL CCW WINDING:
    #   Floor (0..3): [0,2,1],[0,3,2] -> +Y (upward)
    #   Firewall (4..7): [4,5,6],[4,6,7] -> +Z (inward)
    #   Left wall (8..11): [8,10,9],[8,11,10] -> +X (inward! Previous [8,9,10] was -X outward & backface-culled!)
    #   Right wall (12..15): [12,14,13],[12,15,14] -> -X (inward! Previous [12,13,14] was +X outward & backface-culled!)
    tub_i = np.array(
        [0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 8, 10, 9, 8, 11, 10, 12, 14, 13, 12, 15, 14],
        dtype=np.uint32,
    )

    # World-space rear-lens & post-_cockpit_xform forward-cone clearance filter for _int_a.m3g ONLY:
    # (1) Clips headrest/airbox/B-pillar triangles strictly behind the driver's head inside the rear-lens corridor.
    # (2) Clears any immediate near-lens forward-ray obstruction (< 0.30m directly ahead of final transformed camera
    #     eye at pt_driver + (0, 0.280, 0.165..0.195), fixing ferrari_499p_23 0.24m & F1 Halo/airbox clips!).
    def _clip_int_world_rear_cam(
        pts_w: np.ndarray, nrm_w: np.ndarray, uv_w: np.ndarray, idx_w: np.ndarray, uv1_w: np.ndarray | None = None
    ):
        if len(idx_w) < 3 or len(pts_w) < 3:
            return (pts_w, nrm_w, uv_w, idx_w, uv1_w) if uv1_w is not None else (pts_w, nrm_w, uv_w, idx_w)
        tw = idx_w.reshape(-1, 3)
        p0, p1, p2 = pts_w[tw[:, 0]], pts_w[tw[:, 1]], pts_w[tw[:, 2]]
        xc_w = (p0[:, 0] + p1[:, 0] + p2[:, 0]) * (1.0 / 3.0)
        yc_w = (p0[:, 1] + p1[:, 1] + p2[:, 1]) * (1.0 / 3.0)
        zc_w = (p0[:, 2] + p1[:, 2] + p2[:, 2]) * (1.0 / 3.0)
        tmax_z = np.maximum(np.maximum(p0[:, 2], p1[:, 2]), p2[:, 2])
        tmin_x = np.minimum(np.minimum(p0[:, 0], p1[:, 0]), p2[:, 0])
        tmax_x = np.maximum(np.maximum(p0[:, 0], p1[:, 0]), p2[:, 0])
        tmin_y = np.minimum(np.minimum(p0[:, 1], p1[:, 1]), p2[:, 1])
        tmax_y = np.maximum(np.maximum(p0[:, 1], p1[:, 1]), p2[:, 1])
        z_cut = float(pt_driver[2]) + 0.34
        y_cut = float(pt_driver[1]) + 0.04
        # On closed-cabin cars keep rear-lens clipping strictly within the driver's headrest lane (0.25m)
        # so left/right door panels (|x - drv_x| >= 0.28m) are NEVER sliced away!
        x_half = 0.62 if is_open_cockpit else 0.25
        x_strad = 0.30 if is_open_cockpit else 0.22
        in_rear_lens = (zc_w > z_cut) & (yc_w > y_cut) & (np.abs(xc_w - drv_x_sync) < x_half)
        straddle_lens = (
            (tmax_z > z_cut + 0.04)
            & (zc_w > z_cut - 0.08)
            & (tmin_x < drv_x_sync + x_strad)
            & (tmax_x > drv_x_sync - x_strad)
            & (tmax_y > y_cut + 0.10)
            & (tmin_y < float(pt_driver[1]) + 0.56)
        )
        # Post-_cockpit_xform near-lens forward sightline cone guard: drop any non-display/non-wheel triangle
        # sitting directly in front of the camera lens (< 0.26m ahead of cam_z0) inside a tight +/-0.12m X / +/-0.09m Y cone!
        _cam_y_fin = float(pt_driver[1]) + 0.280
        _cam_z_fin = float(pt_driver[2]) + 0.165
        _in_near_fwd_cone = (
            (zc_w <= _cam_z_fin + 0.04)
            & (zc_w >= _cam_z_fin - 0.28)
            & (tmin_x < drv_x_sync + 0.10)
            & (tmax_x > drv_x_sync - 0.10)
            & (tmin_y < _cam_y_fin + 0.08)
            & (tmax_y > _cam_y_fin - 0.08)
        )
        keep_w = ~(in_rear_lens | straddle_lens | _in_near_fwd_cone)
        if np.all(keep_w):
            return (pts_w, nrm_w, uv_w, idx_w, uv1_w) if uv1_w is not None else (pts_w, nrm_w, uv_w, idx_w)
        if not np.any(keep_w):
            e_p = np.zeros((0, 3), dtype=np.float32)
            e_uv = np.zeros((0, 2), dtype=np.float32)
            e_i = np.zeros(0, dtype=np.uint32)
            return (e_p, e_p.copy(), e_uv, e_i, e_uv.copy()) if uv1_w is not None else (e_p, e_p.copy(), e_uv, e_i)
        tk = tw[keep_w]
        uk, invk = np.unique(tk, return_inverse=True)
        if uv1_w is not None:
            return pts_w[uk], nrm_w[uk], uv_w[uk], invk.ravel().astype(np.uint32), uv1_w[uk]
        return pts_w[uk], nrm_w[uk], uv_w[uk], invk.ravel().astype(np.uint32)

    if len(int_i) >= 3:
        int_p, int_n, int_uv, int_i, int_uv1 = _clip_int_world_rear_cam(int_p, int_n, int_uv, int_i, int_uv1)
    # Systemic Per-Triangle Inward Backing for Single-Sided/Outward-Facing Door Panels ONLY
    # (runs strictly AFTER watertight decimation so front/back faces never cluster-average and Z-fight;
    # roofs/A-pillars are already double-sided in LOD_A_INT_BODY_mm_ext — backing interior roofs duplicates
    # already-3D headliners like Bentley Flying Spur and causes Z-fighting facets!):
    if (not is_narrow_open_wheel) and len(int_i) >= 3 and len(int_p) >= 3:
        _tw_d = int_i.reshape(-1, 3)
        _p0_d, _p1_d, _p2_d = int_p[_tw_d[:, 0]], int_p[_tw_d[:, 1]], int_p[_tw_d[:, 2]]
        _xc_d = (_p0_d[:, 0] + _p1_d[:, 0] + _p2_d[:, 0]) * (1.0 / 3.0)
        _yc_d = (_p0_d[:, 1] + _p1_d[:, 1] + _p2_d[:, 1]) * (1.0 / 3.0)
        _zc_d = (_p0_d[:, 2] + _p1_d[:, 2] + _p2_d[:, 2]) * (1.0 / 3.0)
        _fn_d = np.cross(_p1_d - _p0_d, _p2_d - _p0_d)
        _fn_l = np.linalg.norm(_fn_d, axis=1) + 1e-8
        _x_band_w = max(0.54, car_half_w * 0.58) * s_cockpit
        _outward_door = (
            (np.abs(_xc_d) >= _x_band_w)
            & (_yc_d >= 0.12)
            & (_yc_d <= float(donor_cam_y_world) + 0.04)
            & (_zc_d >= float(sw_anchor_world[2]) - 0.65)
            & (_zc_d <= float(donor_cam_z_world) + 0.55)
            & ((_fn_d[:, 0] * np.sign(_xc_d)) > 0.15 * _fn_l)
        )
        if np.any(_outward_door):
            _dt = _tw_d[_outward_door]
            _du, _dinv = np.unique(_dt, return_inverse=True)
            # Only add inward door backing within remaining 2 x 31k VBO-safe budget (leaving generous room for
            # chunk-seam boundary vertices so we NEVER trigger a destructive Pass-2 retry over protected parts!)
            if len(int_p) + len(_du) <= 57500:
                _dp = int_p[_du].copy()
                _dp[:, 0] -= np.sign(_dp[:, 0]) * np.float32(0.0014)
                _dn = -int_n[_du]
                _duv = int_uv[_du]
                _duv1 = int_uv1[_du]
                _v0_d = len(int_p)
                _db = _dinv.reshape(-1, 3)[:, [0, 2, 1]].reshape(-1).astype(np.uint32) + np.uint32(_v0_d)
                int_p = np.vstack([int_p, _dp])
                int_n = np.vstack([int_n, _dn])
                int_uv = np.vstack([int_uv, _duv])
                int_uv1 = np.vstack([int_uv1, _duv1])
                int_i = np.concatenate([int_i, _db])
    if len(int_i) >= 3:
        # Strict 2 x 31,000 VBO-safe budget (<= 32,000 verts per M3G chunk, below RR3 0x8000 CreateCombinedBufferObjects
        # limit, and never spilling into unrendered slot #2!).
        # If chunk seam duplication still pushes >2 chunks, re-pack cleanly from `cockpit_sms` (preserving exact
        # atlas tile IDs, intra-tile UV isolation, focus box & protected displays/details — NEVER re-decimating
        # with PBR-only group_ids without uv_local, which previously shredded Bentley's headliner & console!).
        v0_t = len(tub_p)
        int_p_full = np.vstack([tub_p, int_p])
        int_n_full = np.vstack([tub_n, int_n])
        int_uv_full = np.vstack([tub_uv, int_uv])
        int_uv1_full = np.vstack([tub_uv1, int_uv1])
        int_i_full = np.concatenate([tub_i, int_i + v0_t])
        # Sort triangles spatially along Z before chunking so split_mesh_spec emits 2 clean contiguous <=31.5k
        # chunks with minimal seam duplication (~500v vs ~15,000v interleaved -> unlocks full 60k hero budget!).
        _t_z0 = int_i_full.reshape(-1, 3)
        int_i_full = _t_z0[np.argsort(int_p_full[_t_z0, 2].mean(axis=1), kind="mergesort")].reshape(-1).astype(np.uint32)
        int_chunks = m3g.split_mesh_spec(
            m3g.M3gMeshSpec("LOD_A_INT_INTERIOR_mm_int", 2, int_p_full, int_n_full, int_uv_full, int_i_full, uv1=int_uv1_full),
            max_verts=31400,
        )
        for _retry_cap in (55000, 50000, 44000):
            if len(int_chunks) <= 2:
                break
            int_p, int_n, int_uv, int_i, int_atlas, int_uv1 = _pack_cockpit_interior(_retry_cap)
            if len(int_p) > 0:
                int_p = _cockpit_xform(int_p)
            if len(int_i) >= 3:
                int_p, int_n, int_uv, int_i, int_uv1 = _clip_int_world_rear_cam(int_p, int_n, int_uv, int_i, int_uv1)
            int_p_full = np.vstack([tub_p, int_p])
            int_n_full = np.vstack([tub_n, int_n])
            int_uv_full = np.vstack([tub_uv, int_uv])
            int_uv1_full = np.vstack([tub_uv1, int_uv1])
            int_i_full = np.concatenate([tub_i, int_i + v0_t])
            _t_z1 = int_i_full.reshape(-1, 3)
            int_i_full = _t_z1[np.argsort(int_p_full[_t_z1, 2].mean(axis=1), kind="mergesort")].reshape(-1).astype(np.uint32)
            int_chunks = m3g.split_mesh_spec(
                m3g.M3gMeshSpec("LOD_A_INT_INTERIOR_mm_int", 2, int_p_full, int_n_full, int_uv_full, int_i_full, uv1=int_uv1_full),
                max_verts=31500,
            )
    else:
        int_chunks = [m3g.M3gMeshSpec("LOD_A_INT_INTERIOR_mm_int", 2, tub_p, tub_n, tub_uv, tub_i, uv1=tub_uv1)]

    if int_chunks:
        int_slot_names = [
            "LOD_A_INT_INTERIOR_mm_int",
            "LOD_A_INT_BODY_mm_int",
            "LOD_A_INT_ROLLBAR_mm_int",
            "LOD_A_INT_HOOD_mm_int",
        ]
        for ci, ch in enumerate(int_chunks):
            ch.name = int_slot_names[ci] if ci < len(int_slot_names) else f"LOD_A_INT_INTERIOR_mm_int_p{ci}"
            int_specs.append(ch)

    has_real_mirror_l = False
    has_real_mirror_r = False
    if len(ext_i) >= 3:
        tris_e = ext_i.reshape(-1, 3)
        xc_e = ext_p[tris_e, 0].mean(axis=1)
        yc_e = ext_p[tris_e, 1].mean(axis=1)
        zc_e = ext_p[tris_e, 2].mean(axis=1)
        in_hb_e = (
            (xc_e > hb_x0)
            & (xc_e < hb_x1)
            & (zc_e > max(float(eye_rr3[2]), ex_z) + 0.04)
            & (zc_e < ex_z + 0.38)
            & (yc_e > ex_y - 0.32)
            & (yc_e < y_roof_keep)
        )
        valid_ext = (zc_e <= z_cabin_back) & (yc_e >= min(0.30, float(sw_pivot[1]) * 0.40)) & (~in_hb_e)
        x_door_thr = max(0.55, car_half_w * 0.62)
        x_mir_thr = max(0.72, car_half_w * 0.84)
        has_real_int = len(buckets["interior"]) > 0
        # When real AC interior door cards exist, NEVER emit lower exterior painted door shells in _int_a.m3g
        # (prevents outer blue/red paint from clipping through inner door trim & door pockets!).
        y_door_ext_min = (float(sw_pivot[1]) + 0.06) if has_real_int else 0.30

        m_hood = valid_ext & (zc_e < z_hood_split) & (yc_e < cabin_roof_y * 0.78)
        m_mir_l = valid_ext & (~m_hood) & (xc_e < -x_mir_thr) & (zc_e >= z_hood_split - 0.24) & (zc_e <= ex_z + 0.12) & (yc_e > cabin_roof_y * 0.44)
        m_mir_r = valid_ext & (~m_hood) & (xc_e > x_mir_thr) & (zc_e >= z_hood_split - 0.24) & (zc_e <= ex_z + 0.12) & (yc_e > cabin_roof_y * 0.44)
        m_door_l = valid_ext & (~m_hood) & (~m_mir_l) & (xc_e < -x_door_thr) & (zc_e >= z_hood_split) & (yc_e >= y_door_ext_min)
        m_door_r = valid_ext & (~m_hood) & (~m_mir_r) & (xc_e > x_door_thr) & (zc_e >= z_hood_split) & (yc_e >= y_door_ext_min)
        # Merge upper exterior roof, A-pillars, AND painted side-mirror caps into ALWAYS-RENDERED LOD_A_INT_BODY_mm_ext
        # with double-sided backing on upper roof/pillars/mirrors so NO roof, A-pillar, or mirror housing can EVER
        # back-face cull into invisible sky or get gated off by Silvia S15's door/mirror damage nodes!
        m_body = valid_ext & (~m_hood) & ((np.abs(xc_e) <= x_door_thr) | m_door_l | m_door_r | m_mir_l | m_mir_r)
        y_roof_ds_thr = float(sw_pivot[1]) + 0.04

        def _emit_int_ext_slot(
            slot_name: str,
            mask: np.ndarray,
            mv: int,
            double_sided: bool = False,
            double_sided_upper_y: float | None = None,
        ) -> bool:
            if not np.any(mask):
                return False
            ft = tris_e[mask].reshape(-1)
            dec_cap = max(600, mv // 2) if (double_sided or double_sided_upper_y is not None) else mv
            ep, en, euv, ei = cluster_decimate_mesh(
                ext_p, ext_n, ext_uv, ft, max_verts=dec_cap,
                max_stretch_ratio=0.0, max_cell=0.0, allow_area_prune=False,
            )
            if len(ei) < 3:
                return False
            if double_sided and len(ep) <= 12000:
                # Emit inner backing shell so painted side-mirror caps NEVER turn see-through from inside!
                vc_e = len(ep)
                ti_e = ei.reshape(-1, 3)
                ti_b = ti_e[:, [0, 2, 1]] + vc_e
                ep = np.vstack([ep, ep - en * np.float32(0.0008)])
                en = np.vstack([en, -en])
                euv = np.vstack([euv, euv])
                ei = np.concatenate([ti_e.reshape(-1), ti_b.reshape(-1)]).astype(np.uint32)
            elif double_sided_upper_y is not None and len(ep) <= 12000:
                # Emit inward-facing backing strictly for upper roof, A-pillars, and side-mirror caps (above sw_y+4cm)
                # so single-sided painted roofs & A-pillars NEVER turn see-through from inside the cockpit!
                ti_e = ei.reshape(-1, 3)
                up_t = ep[ti_e, 1].mean(axis=1) >= float(double_sided_upper_y)
                if np.any(up_t):
                    ti_up = ti_e[up_t]
                    u_up, inv_up = np.unique(ti_up, return_inverse=True)
                    vc_e = len(ep)
                    ti_b = inv_up.reshape(-1, 3)[:, [0, 2, 1]] + vc_e
                    ep = np.vstack([ep, ep[u_up] - en[u_up] * np.float32(0.0010)])
                    en = np.vstack([en, -en[u_up]])
                    euv = np.vstack([euv, euv[u_up]])
                    ei = np.concatenate([ti_e.reshape(-1), ti_b.reshape(-1)]).astype(np.uint32)
            ep_w = _cockpit_xform(ep)
            ep_w, en, euv, ei = _clip_int_world_rear_cam(ep_w, en, euv, ei)
            if len(ei) < 3:
                return False
            int_specs.append(m3g.M3gMeshSpec(slot_name, 1, ep_w, en, euv, ei))
            return True

        _emit_int_ext_slot("LOD_A_INT_HOOD_mm_ext", m_hood, 22000)
        _emit_int_ext_slot(
            "LOD_A_INT_BODY_mm_ext",
            m_body,
            24000,
            double_sided_upper_y=(None if is_open_cockpit else y_roof_ds_thr),
        )
        # Keep MIRROR_LEFT/RIGHT_mm_ext populated cleanly too (actual guaranteed rendering comes from LOD_A_INT_BODY_mm_ext!)
        has_real_mirror_l = _emit_int_ext_slot("LOD_A_INT_MIRROR_LEFT_mm_ext", m_mir_l, 8000, double_sided=True)
        has_real_mirror_r = _emit_int_ext_slot("LOD_A_INT_MIRROR_RIGHT_mm_ext", m_mir_r, 8000, double_sided=True)

    if len(win_i) >= 3:
        tris_w = win_i.reshape(-1, 3)
        # Keep ONLY outward/forward-facing front windshield triangles (never side windows or inward frit layers!)
        w_v0 = win_p[tris_w[:, 0]]
        w_v1 = win_p[tris_w[:, 1]]
        w_v2 = win_p[tris_w[:, 2]]
        w_fn = np.cross(w_v1 - w_v0, w_v2 - w_v0)
        w_fn_len = np.linalg.norm(w_fn, axis=1) + 1e-8
        w_fn_x = np.abs(w_fn[:, 0]) / w_fn_len
        w_fn_z = w_fn[:, 2] / w_fn_len
        w_zc = win_p[tris_w, 2].mean(axis=1)
        w_yc = win_p[tris_w, 1].mean(axis=1)
        fw_m = (w_zc < ex_z - 0.05) & (w_fn_z <= -0.15) & (w_fn_x < 0.75) & (w_yc > float(sw_pivot[1]) - 0.05)
        if np.any(fw_m):
            ftw = tris_w[fw_m].reshape(-1)
            u_w, inv_w = np.unique(ftw, return_inverse=True)
            # Map cockpit interior windshield to crystal-clear Mip-0 optical glass (0.118, 0.060 -> alpha=0)
            # so looking out onto the track has zero smoky veil while retaining subtle sun Fresnel glints!
            int_win_uv = np.tile(np.array([[0.118, 0.060]], dtype=np.float32), (len(u_w), 1))
            int_specs.append(
                m3g.M3gMeshSpec("LOD_A_INT_GLASS_FRONT_mm_windows", 11, _cockpit_xform(win_p[u_w]), win_n[u_w], int_win_uv, inv_w.astype(np.uint32))
            )

    if len(sw_i) >= 3:
        int_specs.append(m3g.M3gMeshSpec("LOD_A_INT_STEERING_WHEEL_mm_sw", 3, sw_p, sw_n, sw_uv, sw_i, uv1=sw_uv1))
    elif not is_motorcycle:
        # Clean matte charcoal steering wheel ring fallback for exterior-only AC car mods (e.g. FF91);
        # never emit a circular car steering wheel on motorcycles (e.g. 2sloww_hayabusa)!
        n_seg = 24
        r_maj, r_min = 0.165, 0.018
        sw_fb_p, sw_fb_n, sw_fb_i = [], [], []
        for si in range(n_seg):
            a0 = 2.0 * math.pi * si / n_seg
            ca, sa = math.cos(a0), math.sin(a0)
            for tj in range(6):
                b0 = 2.0 * math.pi * tj / 6
                cb, sb = math.cos(b0), math.sin(b0)
                rr = r_maj + r_min * cb
                sw_fb_p.append([rr * ca, rr * sa, r_min * sb])
                sw_fb_n.append([cb * ca, cb * sa, sb])
        for si in range(n_seg):
            sn = (si + 1) % n_seg
            for tj in range(6):
                tn = (tj + 1) % 6
                i0, i1, i2, i3 = si * 6 + tj, sn * 6 + tj, sn * 6 + tn, si * 6 + tn
                sw_fb_i.extend([i0, i1, i2, i0, i2, i3])
        fb_sw_p = np.array(sw_fb_p, dtype=np.float32)
        fb_sw_n = np.array(sw_fb_n, dtype=np.float32)
        fb_sw_uv = np.full((len(fb_sw_p), 2), 0.5, dtype=np.float32)
        fb_sw_uv1 = np.tile(np.array([[3.5, 0.35]], dtype=np.float32), (len(fb_sw_p), 1))
        int_specs.append(m3g.M3gMeshSpec("LOD_A_INT_STEERING_WHEEL_mm_sw", 3, fb_sw_p, fb_sw_n, fb_sw_uv, np.array(sw_fb_i, dtype=np.uint32), uv1=fb_sw_uv1))

    # Real-Time 3D Rearview Mirror Glass -> RR3's ALWAYS-RENDERED car_mirror slot (LOD_A_INT_MIRROR_GLASS_mm_int):
    # Note: donor 2000_nissan_silvias15 gates LOD_A_INT_MIRROR_GLASS_LEFT/RIGHT_mm_int behind door-mirror
    # damage state (causing side mirror glass to drop out!), whereas LOD_A_INT_MIRROR_GLASS_mm_int is rendered
    # unconditionally every frame with live 6-face <car_reflection_cube>! Merging CENTER + LEFT + RIGHT into
    # LOD_A_INT_MIRROR_GLASS_mm_int — with each mirror half pre-compensated for CENTER's exact u_MirrorPitch /
    # u_MirrorYaw and its own optical normal N_opt = normalize(R_want - I) — guarantees ALL 3 mirrors show live
    # 3D rearview reflections (including AI cars behind!) on 100% of cars!
    half_w_est = car_half_w
    cam_eye_world = np.array([float(sw_anchor_world[0]), float(donor_cam_y_world), float(donor_cam_z_world)], dtype=np.float64)
    # All 3 mirrors share LOD_A_INT_MIRROR_GLASS_mm_int's uniform rotation (Silvia S15 CENTER: +5.6 deg pitch, +3.6 deg yaw)
    center_pitch_deg, center_yaw_deg = (5.6, 3.6) if donor == "2000_nissan_silvias15" else (0.0, 0.0)
    _donor_mir_r_want = {
        # Match side-mirror horizon pitch (-0.03..-0.04) so overhead rearview mirrors & low dash digital
        # rearview cameras (e.g. M4 GT3 MIRRORC) reflect live rear track/barriers/cars instead of solid sky!
        "center": np.array([0.0, -0.03, 0.999], dtype=np.float64),
        "left": np.array([-0.14, -0.04, 0.99], dtype=np.float64),
        "right": np.array([0.14, -0.04, 0.99], dtype=np.float64),
    }

    def _build_mirror_half_geom(side: str) -> tuple[np.ndarray, np.ndarray, np.ndarray] | None:
        x_center_thr = max(0.32, car_half_w * 0.42)
        mp_list, mn_list, mi_list = [], [], []
        voff = 0
        for sm in buckets["mirror_glass"]:
            if len(sm.indices) < 3 or len(sm.positions) < 3:
                continue
            tris_mg = sm.indices.reshape(-1, 3)
            xc_mg = sm.positions[tris_mg, 0].mean(axis=1)
            if side == "center":
                mask_mg = np.abs(xc_mg) < x_center_thr
            elif side == "left":
                mask_mg = xc_mg <= -x_center_thr
            else:
                mask_mg = xc_mg >= x_center_thr
            if not np.any(mask_mg):
                continue
            st = tris_mg[mask_mg]
            u_m, inv_m = np.unique(st, return_inverse=True)
            mp_list.append(_cockpit_xform(sm.positions[u_m]))
            mn_list.append(sm.normals[u_m])
            mi_list.append(inv_m.ravel().astype(np.uint32) + voff)
            voff += len(u_m)
        if not mp_list:
            return None
        mp = np.vstack(mp_list).astype(np.float32)
        mn_raw = np.vstack(mn_list).astype(np.float32)
        mi = np.concatenate(mi_list).astype(np.uint32)
        if len(mp) > 3000:
            muv_tmp = np.full((len(mp), 2), 0.5, dtype=np.float32)
            mp, mn_raw, _, mi = cluster_decimate_mesh(mp, mn_raw, muv_tmp, mi, max_verts=3000)
        if len(mi) < 3:
            return None

        # Compute exact optical normal N_opt = normalize(R_want - I) from driver's eye to this mirror's centroid.
        # Overhead mirrors use RR3 Silvia S15's empirically verified horizon pitch (+0.14); low dashboard-mounted
        # digital rearview screens below eye level (e.g. Ferrari 296 GT3 MIRRORC) use +0.08 so they show trailing cars!
        m_ctr = mp.mean(axis=0).astype(np.float64)
        inc = m_ctr - cam_eye_world
        inc = inc / (np.linalg.norm(inc) + 1e-8)
        if side == "center" and m_ctr[1] < cam_eye_world[1] - 0.01:
            r_want = np.array([0.0, -0.04, 0.999], dtype=np.float64)
        else:
            r_want = _donor_mir_r_want[side]
        r_want = r_want / (np.linalg.norm(r_want) + 1e-8)
        n_opt = r_want - inc
        n_opt = n_opt / (np.linalg.norm(n_opt) + 1e-8)

        # Pre-compensate LOD_A_INT_MIRROR_GLASS_mm_int's u_MirrorPitch (+pitch X) & u_MirrorYaw (-yaw Y)
        p_rad = math.radians(center_pitch_deg)
        y_rad = math.radians(center_yaw_deg)
        cp_m, sp_m = math.cos(p_rad), math.sin(p_rad)
        cy_m, sy_m = math.cos(y_rad), math.sin(y_rad)
        nx1 = n_opt[0]
        ny1 = n_opt[1] * cp_m + n_opt[2] * sp_m
        nz1 = -n_opt[1] * sp_m + n_opt[2] * cp_m
        n_comp = np.array([nx1 * cy_m - nz1 * sy_m, ny1, nx1 * sy_m + nz1 * cy_m], dtype=np.float64)
        n_comp = n_comp / (np.linalg.norm(n_comp) + 1e-8)

        # Blend 90% calibrated optical normal + 10% smooth curvature (aligned to n_comp)
        mn_len = np.linalg.norm(mn_raw, axis=1, keepdims=True)
        mn_u = np.where(mn_len > 1e-6, mn_raw / np.maximum(mn_len, 1e-6), n_comp.astype(np.float32))
        flip_n = (mn_u @ n_comp.astype(np.float32)) < 0.0
        mn_u[flip_n] *= -1.0
        mn_final = 0.90 * n_comp.astype(np.float32)[None, :] + 0.10 * mn_u
        mn_final = mn_final / (np.linalg.norm(mn_final, axis=1, keepdims=True) + 1e-8)

        # Enforce driver-facing CCW winding on every triangle so mirror glass NEVER back-face culls!
        tris_out = mi.reshape(-1, 3).copy()
        v0, v1, v2 = mp[tris_out[:, 0]], mp[tris_out[:, 1]], mp[tris_out[:, 2]]
        fn = np.cross(v1 - v0, v2 - v0)
        tc = (v0 + v1 + v2) * (1.0 / 3.0)
        to_eye = cam_eye_world.astype(np.float32)[None, :] - tc
        back_t = np.sum(fn * to_eye, axis=1) < 0.0
        if np.any(back_t):
            tris_out[back_t, 1], tris_out[back_t, 2] = tris_out[back_t, 2].copy(), tris_out[back_t, 1].copy()

        # Subtle +3.5mm offset toward driver along optical normal so glass clears housing & bezel cleanly
        mp = mp + n_opt.astype(np.float32)[None, :] * np.float32(0.0035)
        return mp.astype(np.float32), mn_final.astype(np.float32), tris_out.reshape(-1).astype(np.uint32)

    comb_mir_p, comb_mir_n, comb_mir_i = [], [], []
    comb_voff = 0
    has_center_mir = False
    for m_side in ("center", "left", "right"):
        mg = _build_mirror_half_geom(m_side)
        if mg is not None:
            if m_side == "center":
                has_center_mir = True
            gp_m, gn_m, gi_m = mg
            comb_mir_p.append(gp_m)
            comb_mir_n.append(gn_m)
            comb_mir_i.append(gi_m + comb_voff)
            comb_voff += len(gp_m)

    # Auto-fit a real reflective glass insert onto solid-black center rearview mirror housings
    # (e.g. Ferrari Daytona SP3 black_matt_13/14 where AC author omitted a separate mirror-glass submesh,
    # or merged the center mirror pod into the top windshield header trim!).
    if (not has_center_mir) and (not is_narrow_open_wheel) and cockpit_sms:
        best_cm_box: tuple[float, np.ndarray, np.ndarray] | None = None
        for sm_cm in cockpit_sms:
            if len(sm_cm.positions) < 12 or len(sm_cm.positions) > 8000:
                continue
            p_cm = sm_cm.positions
            c_cm = p_cm.mean(axis=0)
            b0_cm, b1_cm = p_cm.min(axis=0), p_cm.max(axis=0)
            dx_cm, dy_cm, dz_cm = float(b1_cm[0] - b0_cm[0]), float(b1_cm[1] - b0_cm[1]), float(b1_cm[2] - b0_cm[2])
            # Case A: Standalone compact overhead center mirror pod
            if (
                abs(float(c_cm[0])) <= 0.14
                and float(eye_rr3[1]) + 0.04 <= float(c_cm[1]) <= cabin_roof_y - 0.005
                and float(sw_pivot[2]) - 0.30 <= float(c_cm[2]) <= float(eye_rr3[2]) - 0.06
                and 0.12 <= dx_cm <= 0.34 and 0.035 <= dy_cm <= 0.12 and dz_cm <= 0.16 and (dx_cm / max(dy_cm, 1e-3)) >= 1.8
            ):
                sc_cm = dx_cm * dy_cm
                if best_cm_box is None or sc_cm > best_cm_box[0]:
                    best_cm_box = (sc_cm, b0_cm, b1_cm)
            # Case B: Center mirror pod merged into top windshield header trim (e.g. Daytona SP3 black_matt_14):
            # Look for a distinct downward-hanging solid bulge at |x| <= 0.13 that drops >= 4cm below flanking header!
            elif dx_cm > 0.50 and dz_cm <= 0.28 and float(b1_cm[1]) >= float(eye_rr3[1]) + 0.08:
                in_z_band = (p_cm[:, 2] >= float(sw_pivot[2]) - 0.32) & (p_cm[:, 2] <= float(eye_rr3[2]) - 0.05)
                in_y_band = (p_cm[:, 1] >= float(eye_rr3[1]) + 0.03) & (p_cm[:, 1] <= cabin_roof_y + 0.02)
                ctr_pts = p_cm[in_z_band & in_y_band & (np.abs(p_cm[:, 0]) <= 0.12)]
                flank_pts = p_cm[in_z_band & in_y_band & (np.abs(p_cm[:, 0]) >= 0.22) & (np.abs(p_cm[:, 0]) <= 0.42)]
                if len(ctr_pts) >= 24 and len(flank_pts) >= 12:
                    ctr_y_low = float(np.percentile(ctr_pts[:, 1], 5))
                    flank_y_low = float(np.percentile(flank_pts[:, 1], 10))
                    if flank_y_low - ctr_y_low >= 0.038:
                        pod_pts = ctr_pts[ctr_pts[:, 1] <= flank_y_low + 0.005]
                        if len(pod_pts) >= 12:
                            pb0, pb1 = pod_pts.min(axis=0), pod_pts.max(axis=0)
                            pdx, pdy = float(pb1[0] - pb0[0]), float(pb1[1] - pb0[1])
                            if pdx >= 0.11 and 0.032 <= pdy <= 0.12:
                                sc_cm = pdx * pdy
                                if best_cm_box is None or sc_cm > best_cm_box[0]:
                                    best_cm_box = (sc_cm, pb0, pb1)
        if best_cm_box is not None:
            _, b0_cm, b1_cm = best_cm_box
            cx_m = 0.5 * float(b0_cm[0] + b1_cm[0])
            cy_m = 0.5 * float(b0_cm[1] + b1_cm[1])
            hw_m = 0.42 * float(b1_cm[0] - b0_cm[0])
            hh_m = 0.36 * float(b1_cm[1] - b0_cm[1])
            z_front_m = float(b1_cm[2]) + 0.004  # +4mm toward driver (+Z in RR3) clears black bezel cleanly
            quad_ac = np.array(
                [
                    [cx_m - hw_m, cy_m - hh_m, z_front_m],
                    [cx_m + hw_m, cy_m - hh_m, z_front_m],
                    [cx_m + hw_m, cy_m + hh_m, z_front_m],
                    [cx_m - hw_m, cy_m + hh_m, z_front_m],
                ],
                dtype=np.float32,
            )
            qp = _cockpit_xform(quad_ac)
            m_ctr = qp.mean(axis=0).astype(np.float64)
            inc = m_ctr - cam_eye_world
            inc = inc / (np.linalg.norm(inc) + 1e-8)
            r_want = _donor_mir_r_want["center"]
            r_want = r_want / (np.linalg.norm(r_want) + 1e-8)
            n_opt = r_want - inc
            n_opt = n_opt / (np.linalg.norm(n_opt) + 1e-8)
            p_rad = math.radians(center_pitch_deg)
            y_rad = math.radians(center_yaw_deg)
            cp_m, sp_m = math.cos(p_rad), math.sin(p_rad)
            cy_m2, sy_m2 = math.cos(y_rad), math.sin(y_rad)
            nx1 = n_opt[0]
            ny1 = n_opt[1] * cp_m + n_opt[2] * sp_m
            nz1 = -n_opt[1] * sp_m + n_opt[2] * cp_m
            n_comp = np.array([nx1 * cy_m2 - nz1 * sy_m2, ny1, nx1 * sy_m2 + nz1 * cy_m2], dtype=np.float64)
            n_comp = (n_comp / (np.linalg.norm(n_comp) + 1e-8)).astype(np.float32)
            qn = np.tile(n_comp[None, :], (4, 1))
            qi = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32)
            comb_mir_p.append(qp)
            comb_mir_n.append(qn)
            comb_mir_i.append(qi + comb_voff)
            comb_voff += 4
            has_center_mir = True

    has_glass_c = len(comb_mir_p) > 0
    has_glass_l = False  # Stubbed below; real left+right glass is merged into guaranteed-rendered center slot!
    has_glass_r = False
    if has_glass_c:
        all_mp = np.vstack(comb_mir_p)
        all_mn = np.vstack(comb_mir_n)
        all_mi = np.concatenate(comb_mir_i)
        all_muv = np.full((len(all_mp), 2), 0.5, dtype=np.float32)
        int_specs.append(m3g.M3gMeshSpec("LOD_A_INT_MIRROR_GLASS_mm_int", 2, all_mp, all_mn, all_muv, all_mi))

    placeholder_mirrors: list[tuple[str, int, float]] = []
    if not has_glass_c:
        placeholder_mirrors.append(("LOD_A_INT_MIRROR_GLASS_mm_int", 2, 0.0))
    if not has_glass_l:
        placeholder_mirrors.append(("LOD_A_INT_MIRROR_GLASS_LEFT_mm_int", 2, -half_w_est))
    if not has_glass_r:
        placeholder_mirrors.append(("LOD_A_INT_MIRROR_GLASS_RIGHT_mm_int", 2, half_w_est))
    if not has_real_mirror_l:
        placeholder_mirrors.append(("LOD_A_INT_MIRROR_LEFT_mm_ext", 1, -half_w_est))
    if not has_real_mirror_r:
        placeholder_mirrors.append(("LOD_A_INT_MIRROR_RIGHT_mm_ext", 1, half_w_est))
    # Hide any unpopulated mirror slots as tiny invisible stubs below floor (y=-0.15) so they
    # satisfy RR3's missing-mirror check with ZERO floating black dots in the windshield!
    for m_name, m_mat, mx in placeholder_mirrors:
        mir_p = np.array(
            [[mx - 0.001, -0.15, 0.0], [mx + 0.001, -0.15, 0.0],
             [mx + 0.001, -0.151, 0.0], [mx - 0.001, -0.151, 0.0]],
            dtype=np.float32,
        )
        mir_n = np.tile(np.array([[0.0, 0.0, 1.0]], dtype=np.float32), (4, 1))
        mir_uv = np.array([[0.5, 0.5], [0.5, 0.5], [0.5, 0.5], [0.5, 0.5]], dtype=np.float32)
        mir_i = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32)
        int_specs.append(m3g.M3gMeshSpec(m_name, m_mat, mir_p, mir_n, mir_uv, mir_i))

    if len(buckets["interior"]) == 0:
        # Sculpted dashboard cowl for exterior-only AC mods (never blocks windshield!)
        dw = half_w_est * 0.80
        dy1 = float(sw_pivot[1]) + 0.05
        dy0 = max(0.30, float(sw_pivot[1]) - 0.24)
        dz0 = float(sw_pivot[2]) - 0.50
        dz1 = float(sw_pivot[2]) - 0.12
        dash_p = _cockpit_xform(
            np.array([
                [-dw, dy1, dz0], [dw, dy1, dz0], [dw, dy1, dz1], [-dw, dy1, dz1],
                [-dw, dy0, dz1], [dw, dy0, dz1],
            ], dtype=np.float32)
        )
        dash_n = np.array([[0, 1, 0], [0, 1, 0], [0, 0.5, 0.86], [0, 0.5, 0.86], [0, 0, 1], [0, 0, 1]], dtype=np.float32)
        dash_uv = np.full((6, 2), 0.5, dtype=np.float32)
        dash_uv1 = np.tile(np.array([[2.5, 0.25]], dtype=np.float32), (6, 1))
        dash_i = np.array([0, 2, 1, 0, 3, 2, 3, 5, 2, 3, 4, 5], dtype=np.uint32)
        int_specs.append(m3g.M3gMeshSpec("LOD_A_INT_BODY_mm_int" if len(int_i) >= 3 else "LOD_A_INT_INTERIOR_mm_int", 2, dash_p, dash_n, dash_uv, dash_i, uv1=dash_uv1))
    m3g_int = m3g.build_vehicle_m3g(int_specs, m3g.VEHICLE_INT_MATERIALS, num_uv_sets=2, max_submesh_verts=32000)
    # Match Stock Silvia S15 _int_b.m3g exact mesh prefixes (LOD_B_INT_INTERIOR_mm_int & LOD_B_INT_STEERING_WHEEL_mm_sw
    # while keeping LOD_A_INT_* exterior/hood/mirror slots) so INT_B cockpit LOD never renders invisible!
    int_b_specs: list[m3g.M3gMeshSpec] = []
    for _sp in int_specs:
        _bnm = _sp.name
        if _bnm == "LOD_A_INT_INTERIOR_mm_int":
            _bnm = "LOD_B_INT_INTERIOR_mm_int"
        elif _bnm == "LOD_A_INT_STEERING_WHEEL_mm_sw":
            _bnm = "LOD_B_INT_STEERING_WHEEL_mm_sw"
        int_b_specs.append(
            m3g.M3gMeshSpec(_bnm, _sp.mat_index, _sp.positions, _sp.normals, _sp.uv0, _sp.indices, _sp.colors, _sp.uv1)
        )
    m3g_int_b = m3g.build_vehicle_m3g(int_b_specs, m3g.VEHICLE_INT_MATERIALS, num_uv_sets=2, max_submesh_verts=32000)

    # pt_driver was already computed above alongside donor_cam_{y,z}_world so exterior driver helmet and
    # Cockpit Cam stay 100% locked across sedans, SUVs, GT3s, LMH hypercars, and center-seat F1 cars!

    points_entries = [
        (0, "POINT_WHEEL_FL", pt_w_fl, None),
        (0, "POINT_WHEEL_BL", pt_w_bl, None),
        (0, "POINT_WHEEL_FR", pt_w_fr, None),
        (0, "POINT_WHEEL_BR", pt_w_br, None),
        (0, "POINT_HEADLIGHT_LEFT", pt_hl_l, None),
        (0, "POINT_HEADLIGHT_RIGHT", pt_hl_r, None),
        (0, "POINT_BRAKELIGHT_LEFT", pt_bl_l, None),
        (0, "POINT_BRAKELIGHT_RIGHT", pt_bl_r, None),
        (0, "POINT_BRAKELIGHT_CENTER", pt_bl_c, None),
        (0, "POINT_EXHAUST_01", (-car_half_w * 0.25, 0.26, car_len_rear * 0.98), None),
        (0, "POINT_EXHAUST_02", (car_half_w * 0.25, 0.26, car_len_rear * 0.98), None),
        (0, "HINGE_DOOR_LEFT", (-car_half_w * 0.88, float(sw_pivot[1]) - 0.08, float(sw_pivot[2]) - 0.35), None),
        (0, "HINGE_DOOR_RIGHT", (car_half_w * 0.88, float(sw_pivot[1]) - 0.08, float(sw_pivot[2]) - 0.35), None),
        (0, "HINGE_MIRROR_LEFT", (-car_half_w * 0.94, float(bmax[1]) * 0.68, float(sw_pivot[2]) - 0.24), None),
        (0, "HINGE_MIRROR_RIGHT", (car_half_w * 0.94, float(bmax[1]) * 0.68, float(sw_pivot[2]) - 0.24), None),
        (0, "POINT_DRIVER", pt_driver, None),
    ]
    int_points_entries = [
        (0, "POINT_GEARSTICK", (0.0, max(0.15, float(sw_anchor_world[1]) - 0.14), float(sw_anchor_world[2]) + 0.04), None),
        (0, "POINT_STEERING_WHEEL", (float(sw_anchor_world[0]), float(sw_anchor_world[1]) + float(sw_point_y_nudge), float(sw_anchor_world[2])), None),
    ]

    pts_bytes = m3g.write_points_v2(points_entries)
    int_pts_bytes = m3g.write_points_v2(int_points_entries)

    # Color-faithful AC -> RR3 albedo calibration:
    # Keep rich automotive paint depth (gamma=1.0) on ALL colored skins (chroma > 0.07) so metallic/clearcoat
    # reflections contrast deeply against true lacquer pigment; use gentle 0.94 lift only on monochrome dark skins!
    ext_arr = np.asarray(ext_atlas.convert("RGB"), dtype=np.float32) / 255.0
    ext_chroma = float((ext_arr.max(axis=2) - ext_arr.min(axis=2)).mean())
    ext_gamma = 1.0 if ext_chroma > 0.07 else 0.94
    ext_atlas_cal = _calibrate_ac_albedo_for_rr3(ext_atlas, gamma=ext_gamma, floor_lift=0.0)
    # Brighten exterior cabin slightly so leather seats, headrests & steering wheel read crisply through glass!
    # Keep interior/SW atlas calibration gentle (gamma=0.94, floor_lift=0.0) so piano-black stays deep,
    # OLED bezels stay crisp black, and bright infotainment screens never wash out to white!
    cab_atlas_cal = _calibrate_ac_albedo_for_rr3(cab_atlas, gamma=0.80, floor_lift=0.035)
    int_atlas_cal = _calibrate_ac_albedo_for_rr3(int_atlas, gamma=0.94, floor_lift=0.0)
    sw_atlas_cal = _calibrate_ac_albedo_for_rr3(sw_atlas, gamma=0.94, floor_lift=0.0)
    misc_atlas_rgba = _make_misc_with_spec_alpha(misc_atlas)

    # Encode all textures to .dxt.dds.z (misc uses DXT5 so SPEC_MASK_IN_ALPHA keeps carbon/plastic matte!)
    log("[AC->RR3 Car] Encoding DXT1/DXT5 textures (.dxt.dds.z)...")
    z_ext = m3g.encode_image_to_z_dds(ext_atlas_cal, fmt="DXT1", target_size=(max_tex_dim, max_tex_dim), texconv_path=tc)
    z_misc = m3g.encode_image_to_z_dds(misc_atlas_rgba, fmt="DXT5", target_size=(min(1024, max_tex_dim), min(1024, max_tex_dim)), texconv_path=tc)
    z_lights = m3g.encode_image_to_z_dds(light_atlas, fmt="DXT1", target_size=(min(512, max_tex_dim), min(512, max_tex_dim)), texconv_path=tc)
    z_cab = m3g.encode_image_to_z_dds(cab_atlas_cal, fmt="DXT1", target_size=(cab_atlas_dim, cab_atlas_dim), texconv_path=tc)
    z_int = m3g.encode_image_to_z_dds(int_atlas_cal, fmt="DXT1", target_size=(int_atlas_dim, int_atlas_dim), texconv_path=tc)
    z_sw = m3g.encode_image_to_z_dds(sw_atlas_cal, fmt="DXT1", target_size=(sw_atlas_dim, sw_atlas_dim), texconv_path=tc)
    z_wheel = m3g.encode_image_to_z_dds(wheel_atlas, fmt="DXT1", target_size=(min(512, max_tex_dim), min(512, max_tex_dim)), texconv_path=tc)
    # Build per-pixel exterior gloss/clearcoat mask matching ext_atlas (and single-texture AC txMaps if present).
    # Glossy painted areas get rich automotive clearcoat (R~178, G=255, B~86) with zero liquid-chrome blowout;
    # dark carbon fiber aero, rear wing endplates & matte black vents get authentic satin-matte (R~24, G=255, B~224).
    ext_tx_maps: Image.Image | None = None
    ext_unique_keys = {sm.tex_key for sm in buckets["ext"]}
    if len(ext_unique_keys) == 1 and buckets["ext"]:
        for node in kn5.meshes:
            if not node.active or not node.visible or node.material_id < 0 or node.material_id >= len(kn5.materials):
                continue
            m_cand = kn5.materials[node.material_id]
            if _classify_ac_car_mesh(
                node, m_cand, light_mesh_names, brake_mesh_names,
                has_cockpit_hr=has_cockpit_hr, generic_name_stems=generic_name_stems,
            ) == "ext":
                maps_name = m_cand.textures.get("txMaps", "")
                if maps_name:
                    ext_tx_maps = _load_raw_tex_rgba(maps_name)
                break
    paint_mask_img = _make_ac_paint_mask(ext_atlas, tx_maps_img=ext_tx_maps, size=min(512, max_tex_dim))
    z_mask = m3g.encode_image_to_z_dds(paint_mask_img, fmt="DXT1", target_size=(min(512, max_tex_dim), min(512, max_tex_dim)), texconv_path=tc)
    # Soft elliptical under-car contact shadow
    z_sha = m3g.encode_image_to_z_dds(_make_underbody_shadow(256), fmt="DXT1", target_size=(256, 256), texconv_path=tc)
    # Fully transparent blank badges texture so donor brand logos don't bleed onto AC car
    z_badges = m3g.encode_solid_z_dds((0, 0, 0, 0), size=64, fmt="DXT5", texconv_path=tc)
    # Neutral bright vehicle shadow atlases matching stock 256x256 / 512x512 dimensions exactly
    z_int_shadows = m3g.encode_shadow_bin_z_dds((245, 245, 245, 255), num_chunks=128, size=256, fmt="DXT1", texconv_path=tc)
    z_ext_shadows = m3g.encode_shadow_bin_z_dds((245, 245, 245, 255), num_chunks=65, size=512, fmt="DXT1", texconv_path=tc)

    # Preserve any existing localized i18n keys (name_zh/name_zh_tw/name_ja/brand_zh/brand_ja/category)
    # when re-converting an already-installed mod folder on disk!
    mod_root = pathlib.Path(output_root) / "mods" / "cars" / final_mod_id
    veh_dir = mod_root / "files" / ".depot" / "vehicles" / donor
    liv_dir = veh_dir / "livery"
    _prev_i18n: dict[str, Any] = {}
    _prev_mj = mod_root / "mod.json"
    if _prev_mj.is_file():
        try:
            _old_m = json.loads(_prev_mj.read_text(encoding="utf-8"))
            for _ik, _iv in _old_m.items():
                if _ik == "category" or _ik.startswith(("name_", "brand_", "desc_")):
                    _prev_i18n[_ik] = _iv
        except Exception:
            pass
    if mod_root.exists():
        shutil.rmtree(mod_root)
    liv_dir.mkdir(parents=True, exist_ok=True)

    preset = DONOR_CAR_PRESETS.get(donor, {})

    # M3G models (LOD_H uses tiny invisible stub so Bumper Cam is 100% unobstructed!)
    (veh_dir / f"{donor}_a.m3g").write_bytes(m3g_a)
    (veh_dir / f"{donor}_b.m3g").write_bytes(m3g_b)
    (veh_dir / f"{donor}_c.m3g").write_bytes(m3g_c)
    (veh_dir / f"{donor}_d.m3g").write_bytes(m3g_d)
    (veh_dir / f"{donor}_e.m3g").write_bytes(m3g_e)
    for extra_lod in preset.get("extra_m3gs", ["f", "g", "h"]):
        _lod_bytes = m3g_h if extra_lod == "h" else (m3g_f if extra_lod == "f" else (m3g_g if extra_lod == "g" else m3g_e))
        (veh_dir / f"{donor}_{extra_lod}.m3g").write_bytes(_lod_bytes)
    (veh_dir / f"{donor}_shared.m3g").write_bytes(m3g_shared)
    (veh_dir / f"{donor}_int_a.m3g").write_bytes(m3g_int)
    (veh_dir / f"{donor}_int_b.m3g").write_bytes(m3g_int_b)

    # Points
    (veh_dir / f"{donor}.points").write_bytes(pts_bytes)
    (veh_dir / f"{donor}_int.points").write_bytes(int_pts_bytes)

    # Textures
    (liv_dir / "mod_ext.dxt.dds.z").write_bytes(z_ext)
    (liv_dir / f"{donor}_ext.dxt.dds.z").write_bytes(z_ext)
    for liv_name in preset.get("liveries", []):
        (liv_dir / liv_name).write_bytes(z_ext)

    (veh_dir / f"{donor}_misc.dxt.dds.z").write_bytes(z_misc)
    (veh_dir / f"{donor}_lights.dxt.dds.z").write_bytes(z_lights)
    (veh_dir / f"{donor}_cab.dxt.dds.z").write_bytes(z_cab)
    for cv in preset.get("extra_cab_variants", []):
        (veh_dir / f"{donor}_cab_{cv}.dxt.dds.z").write_bytes(z_cab)
    (veh_dir / f"{donor}_int.dxt.dds.z").write_bytes(z_int)
    for iv in preset.get("extra_int_variants", []):
        (veh_dir / f"{donor}_int_{iv}.dxt.dds.z").write_bytes(z_int)
    (veh_dir / f"{donor}_sw.dxt.dds.z").write_bytes(z_sw)
    (veh_dir / f"{donor}_wheel.dxt.dds.z").write_bytes(z_wheel)
    (veh_dir / f"{donor}_wheel_blur.dxt.dds.z").write_bytes(z_wheel)
    for wv in preset.get("extra_wheel_variants", []):
        (veh_dir / f"{donor}_wheel_{wv}.dxt.dds.z").write_bytes(z_wheel)
        (veh_dir / f"{donor}_wheel_{wv}_blur.dxt.dds.z").write_bytes(z_wheel)
    (veh_dir / f"{donor}_mask.dxt.dds.z").write_bytes(z_mask)
    (veh_dir / f"{donor}_sha.dxt.dds.z").write_bytes(z_sha)
    (veh_dir / f"{donor}_badges.dxt.dds.z").write_bytes(z_badges)
    (veh_dir / f"{donor}_base.dxt.dds.z").write_bytes(z_ext)
    (veh_dir / f"{donor}_int_shadows.dxt.dds.z.bin").write_bytes(z_int_shadows)
    (veh_dir / f"{donor}_ext_shadows_high.dxt.dds.z.bin").write_bytes(z_ext_shadows)

    total_verts = sum(len(s.positions) for s in lod_a_specs)
    total_tris = sum(len(s.indices) // 3 for s in lod_a_specs)
    wheelbase = abs(pt_w_bl[2] - pt_w_fl[2])

    _norm_drivetrain, _is_rally_int, _rally_class = _classify_rally_metadata(
        final_mod_id, display_name, ui_meta=ui_meta, drivetrain=str(physics_meta.get("drivetrain", "RWD")),
    )
    meta = {
        "type": "car",
        "id": final_mod_id,
        "name": display_name,
        "brand": brand,
        "donor": donor,
        "skin": chosen_skin,
        "source": car_dir.name,
        "verts_lod_a": int(total_verts),
        "tris_lod_a": int(total_tris),
        "wheelbase_m": round(float(wheelbase), 3),
        "dimensions_m": [
            round(float(bmax[0] - bmin[0]), 3),
            round(float(bmax[1]), 3),
            round(float(bmax[2] - bmin[2]), 3),
        ],
        "power_scale": physics_meta["power_scale"],
        "brake_scale": physics_meta["brake_scale"],
        "top_speed_kmh": physics_meta["top_speed_kmh"],
        "gears": int(physics_meta["gears"]),
        "is_ev": 1 if physics_meta["is_ev"] else 0,
        "drivetrain": _norm_drivetrain,
        "is_rally": int(_is_rally_int),
        "rally_class": _rally_class,
        "gear_fracs": physics_meta["gear_fracs"],
        "physics": physics_meta,
        "has_brake_lights": bool(len(brk_l_i) >= 3 or len(brk_r_i) >= 3 or len(brk_c_i) >= 3),
        "created_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    }
    if _prev_i18n:
        meta.update(_prev_i18n)
    (mod_root / "mod.json").write_text(json.dumps(meta, indent=2, ensure_ascii=False), encoding="utf-8")
    # Emit 256x116 studio preview.png for the Switch v0.43.0 Graphical Car Browser
    try:
        prev_cands: list[pathlib.Path] = []
        if chosen_skin:
            for ext in ("preview.jpg", "preview.png", "preview.jpeg"):
                prev_cands.append(car_dir / "skins" / chosen_skin / ext)
        skins_root = car_dir / "skins"
        if skins_root.is_dir():
            for sd in sorted(skins_root.iterdir()):
                if sd.is_dir():
                    for ext in ("preview.jpg", "preview.png", "preview.jpeg"):
                        if (sd / ext).is_file():
                            prev_cands.append(sd / ext)
                            break
        prev_cands.extend([car_dir / "ui" / "badge.png", car_dir / "logo.png"])
        src_prev = next((p for p in prev_cands if p.is_file()), None)
        if src_prev is not None:
            im_p = ImageOps.fit(Image.open(src_prev).convert("RGB"), (256, 116),
                                method=Image.Resampling.LANCZOS, centering=(0.5, 0.56))
            im_p = ImageEnhance.Contrast(im_p).enhance(1.04)
            rgba_p = im_p.convert("RGBA")
            grad_p = Image.new("RGBA", (256, 116), (0, 0, 0, 0))
            gd_p = ImageDraw.Draw(grad_p)
            for gy in range(67, 116):
                t = (gy - 67) / 49.0
                gd_p.line([(0, gy), (256, gy)], fill=(8, 12, 20, int(255 * 0.38 * t * t)))
            Image.alpha_composite(rgba_p, grad_p).convert("RGB").save(
                mod_root / "preview.png", format="PNG", optimize=True
            )
    except Exception:
        pass
    if live_dash_meta is not None:
        z_target = z_sw if live_dash_meta["target"] == "sw" else z_int
        t_dim = sw_atlas_dim if live_dash_meta["target"] == "sw" else int_atlas_dim
        h0, h1 = _compute_dds_mip_hash64(z_target)
        dash_w = min(512, t_dim // 2)
        dash_h = min(256, max(128, t_dim // 4))
        live_dash_meta["atlas_w"] = int(t_dim)
        live_dash_meta["atlas_h"] = int(t_dim)
        live_dash_meta["rect"] = [0, 0, int(dash_w), int(dash_h)]
        live_dash_meta["tex_hash_m0"] = h0
        live_dash_meta["tex_hash_m1"] = h1
        (mod_root / "dash_hud.json").write_text(
            json.dumps(live_dash_meta, indent=2, ensure_ascii=False), encoding="utf-8"
        )
    log(
        f"[AC->RR3 Car] DONE -> {mod_root}\n"
        f"  Car: {display_name} | Donor: {donor} | LOD_A: {total_verts:,} verts, {total_tris:,} tris | WB: {wheelbase:.2f}m"
    )
    return meta


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Convert an Assetto Corsa car mod into an RR3 Switch car mod package.")
    ap.add_argument("source", type=pathlib.Path, help="Path to AC car directory or .kn5 file")
    ap.add_argument("-o", "--output", type=pathlib.Path, default=pathlib.Path("."), help="Output root (creates mods/cars/<id>/)")
    ap.add_argument("--donor", default=DEFAULT_DONOR_CAR, help=f"RR3 donor vehicle slot (default: {DEFAULT_DONOR_CAR})")
    ap.add_argument("--skin", default=None, help="Optional AC skin subfolder name")
    ap.add_argument("--id", dest="mod_id", default=None, help="Custom mod ID (default: sanitized folder name)")
    ap.add_argument("--max-tex", type=int, default=2048, choices=(256, 512, 1024, 2048), help="Max exterior atlas resolution")
    args = ap.parse_args(argv)
    convert_ac_car(args.source, args.output, donor=args.donor, skin=args.skin, mod_id=args.mod_id, max_tex_dim=args.max_tex)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
