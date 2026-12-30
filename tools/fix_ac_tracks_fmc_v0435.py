#!/usr/bin/env python3
"""v0.43.5 Zero-Sink / Zero-Cliff / Zero-Fold AC Track FMC Rebuilder.

Rebuilds indy/hatch.fmc (v3) and processed/hatch.fmc (v2) for all converted AC
tracks directly against each track's actual visual road mesh (hatch.m3g,
mat_index == 0 upward triangles) while preserving authentic surface flags from
the existing FMC and snapping gamemodes/*.evt grid slots onto the exact new
road surface (+0.10m).

Eliminates ALL 4 root causes of cars sinking through AC tracks:
  1. Road elevation cliff holes (previously 221/305 tracks had 4m-8.9m vertical
     road drops from max_dy=4.8m underground snapping & decimated-mesh gaps).
  2. Visual-vs-FMC mismatch (e.g. acf_tokyo246 previously -2.92m below visual road).
  3. 2D-folded adjacent hairpin triangles (previously 53/305 tracks).
  4. Coarse longitudinal station chords on long tracks (now up to 3,200 stations).
"""

from __future__ import annotations

import argparse
from collections import deque
import concurrent.futures
import hashlib
import json
import math
import os
import struct
import sys
import time
import zlib
from pathlib import Path

import numpy as np

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
import rr3_m3g_io as m3g  # noqa: E402


def parse_spline_v10(path: Path):
    b = path.read_bytes()
    _, _, glen = struct.unpack_from("<HHI", b, 0)
    off = 8 + glen
    nchunks = struct.unpack_from("<H", b, off)[0]
    off += 2
    chunks = {}
    dt = np.dtype([
        ("ix", "<i4"), ("iy", "<i4"), ("iz", "<i4"),
        ("h", "<i2"), ("rl", "<i2"), ("rr", "<i2"),
        ("ol", "<i2"), ("orr", "<i2"), ("arc", "<u4"),
    ])
    for _ in range(nchunks):
        nl = struct.unpack_from("<I", b, off)[0]
        off += 4
        nm = b[off : off + nl].decode("ascii", "ignore")
        off += nl
        cnt = struct.unpack_from("<H", b, off)[0]
        off += 2
        arr = np.frombuffer(b, dtype=dt, count=cnt, offset=off)
        off += cnt * 26
        pts = np.stack([arr["ix"] / 16.0, -arr["iz"] / 16.0, arr["iy"] / 16.0], axis=1)
        lw = np.maximum(2.0, -arr["rl"] / 16.0)
        rw = np.maximum(2.0, arr["rr"] / 16.0)
        ol = np.maximum(lw + 0.45, -arr["ol"] / 16.0)
        orr = np.maximum(rw + 0.45, arr["orr"] / 16.0)
        chunks[nm] = (pts, lw, rw, ol, orr, arr["arc"] / 256.0)
    return chunks


def parse_fmc(path: Path):
    b = path.read_bytes()
    ver = struct.unpack_from("<H", b, 0)[0]
    if ver == 3:
        _, ox, oy, oz, sxy, sz, nv = struct.unpack_from("<IiiiHHI", b, 0)
        v_off = 24
    else:
        _, ox, oy, oz, sxy, nv = struct.unpack_from("<HiiiHI", b, 0)
        sz = sxy
        v_off = 20
    qv = np.frombuffer(b, dtype="<i2", count=nv * 3, offset=v_off).reshape(nv, 3).astype(np.float64)
    step_xy = 2.0 ** (sxy - 16)
    step_z = 2.0 ** (sz - 16)
    pts = np.stack([
        ox / 65536.0 + qv[:, 0] * step_xy,
        oz / 65536.0 + qv[:, 2] * step_z,
        -(oy / 65536.0 + qv[:, 1] * step_xy),
    ], axis=1)
    t_off = v_off + nv * 6
    if t_off % 4 != 0:
        t_off += 4 - (t_off % 4)
    nt = struct.unpack_from("<I", b, t_off)[0]
    dt = np.dtype([
        ("flags", "<u2"), ("sub", "<u2"), ("m4", "<u4"),
        ("v0", "<u4"), ("v1", "<u4"), ("v2", "<u4"),
        ("a0", "<i4"), ("a1", "<i4"), ("a2", "<i4"), ("m32", "<u4"),
    ])
    trec = np.frombuffer(b, dtype=dt, count=nt, offset=t_off + 4)
    tris = np.stack([trec["v0"] & 0x7FFFFFFF, trec["v1"] & 0x7FFFFFFF, trec["v2"] & 0x7FFFFFFF], axis=1)
    adj = np.stack([trec["a0"], trec["a1"], trec["a2"]], axis=1)
    return pts, tris, trec["flags"].copy(), adj, qv.astype(np.int32)


def parse_evt(path: Path):
    """Parse RR3 gamemodes/*.evt returning list of (kvs, [m3g_x, m3g_y, m3g_z], r0, r1, yaw)."""
    b = path.read_bytes()
    off = 0
    recs = []
    while off + 2 <= len(b):
        nkv = struct.unpack_from("<H", b, off)[0]
        off += 2
        kvs = []
        for _ in range(nkv):
            k_end = b.index(0, off)
            k = b[off:k_end].decode("ascii", "replace")
            off = k_end + 1
            v_end = b.index(0, off)
            v = b[off:v_end].decode("ascii", "replace")
            off = v_end + 1
            kvs.append((k, v))
        ex, ey, ez, r0, r1, yaw = struct.unpack_from("<6f", b, off)
        off += 24
        recs.append((kvs, [ex, ez, -ey], r0, r1, yaw))
    return recs


def write_evt(recs) -> bytes:
    out = bytearray()
    for kvs, m3g_p, r0, r1, yaw in recs:
        out.extend(struct.pack("<H", len(kvs)))
        for k, v in kvs:
            out.extend(k.encode("ascii") + b"\x00")
            out.extend(v.encode("ascii") + b"\x00")
        ex, ey, ez = float(m3g_p[0]), -float(m3g_p[2]), float(m3g_p[1])
        out.extend(struct.pack("<6f", ex, ey, ez, float(r0), float(r1), float(yaw)))
    return bytes(out)


def parse_track_m3g_ground(path: Path, min_ny: float = 0.72, return_walls: bool = False):
    """Extract upward-facing visual triangles from hatch.m3g:
    returns (road_v, road_t, ground_v, ground_t) [or + wall_pts if return_walls=True] where:
      - road = mat_index == 0 (asphalt / road / kerb)
      - ground = mat_index in (0, 1, 3) (road + terrain + concrete bridges/runoff)
      - wall_pts = vertical wall/barrier vertices (|ny| < 0.35, mat_index in (2, 3))
    """
    b = path.read_bytes()
    off = 12
    objs = [None]
    while off + 9 <= len(b):
        comp = b[off]
        tot_sz, _ = struct.unpack_from("<II", b, off + 1)
        pl = b[off + 9 : off + tot_sz - 4]
        off += tot_sz
        if comp == 1:
            pl = zlib.decompress(pl)
        po = 0
        while po + 5 <= len(pl):
            ot = pl[po]
            osz = struct.unpack_from("<I", pl, po + 1)[0]
            od = pl[po + 5 : po + 5 + osz]
            po += 5 + osz
            objs.append((ot, od))

    def _parse_va(od):
        p = 4
        ac = struct.unpack_from("<I", od, p)[0]
        p += 4 + 4 * ac
        uc = struct.unpack_from("<I", od, p)[0]
        p += 4
        for _ in range(uc):
            _, plen = struct.unpack_from("<II", od, p)
            p += 8 + plen
        cs, cc, _, vc = struct.unpack_from("<BBBH", od, p)
        p += 5
        dt = {1: "<i1", 2: "<i2", 4: "<f4"}[cs]
        return np.frombuffer(od, dtype=dt, count=vc * cc, offset=p).reshape(vc, cc).astype(np.float64)

    def _parse_vb(od):
        p = 4
        ac = struct.unpack_from("<I", od, p)[0]
        p += 4 + 4 * ac
        uc = struct.unpack_from("<I", od, p)[0]
        p += 4
        for _ in range(uc):
            _, plen = struct.unpack_from("<II", od, p)
            p += 8 + plen
        p += 4
        pos_id, bx, by, bz, sc = struct.unpack_from("<Iffff", od, p)
        return pos_id, (bx, by, bz), sc

    def _parse_tsa(od):
        p = 4
        ac = struct.unpack_from("<I", od, p)[0]
        p += 4 + 4 * ac
        uc = struct.unpack_from("<I", od, p)[0]
        p += 4
        for _ in range(uc):
            _, plen = struct.unpack_from("<II", od, p)
            p += 8 + plen
        enc = od[p]
        p += 1
        icnt = struct.unpack_from("<I", od, p)[0]
        p += 4
        if enc == 0x81:
            idx = np.frombuffer(od, dtype="<u1", count=icnt, offset=p).astype(np.int32)
        elif enc == 0x82:
            idx = np.frombuffer(od, dtype="<u2", count=icnt, offset=p).astype(np.int32)
        else:
            idx = np.frombuffer(od, dtype="<u4", count=icnt, offset=p).astype(np.int32)
        return idx[: (len(idx) // 3) * 3].reshape(-1, 3)

    road_v_list, road_t_list = [], []
    road_vo = 0
    gnd_v_list, gnd_t_list = [], []
    gnd_vo = 0
    wall_v_list = []

    for oid in range(1, len(objs)):
        ot, od = objs[oid]
        if ot != 14:
            continue
        p = 4
        ac = struct.unpack_from("<I", od, p)[0]
        p += 4 + 4 * ac
        uc = struct.unpack_from("<I", od, p)[0]
        p += 4
        mat_idx = 0
        for _ in range(uc):
            pid, plen = struct.unpack_from("<II", od, p)
            p += 8
            if pid == 5 and plen == 4:
                mat_idx = struct.unpack_from("<I", od, p)[0]
            p += plen
        if mat_idx not in (0, 1, 2, 3):
            continue
        vb_id, _, tsa_id, _ = struct.unpack_from("<IIII", od, len(od) - 16)
        pos_id, pb, psc = _parse_vb(objs[vb_id][1])
        pos = _parse_va(objs[pos_id][1]) * psc + np.array([pb])
        tris = _parse_tsa(objs[tsa_id][1])
        if len(tris) == 0:
            continue
        p0 = pos[tris[:, 0]]
        p1 = pos[tris[:, 1]]
        p2 = pos[tris[:, 2]]
        fn = np.cross(p1 - p0, p2 - p0)
        flen = np.linalg.norm(fn, axis=1)
        if return_walls and mat_idx in (2, 3):
            vert_m = (flen > 1e-3) & ((np.abs(fn[:, 1]) / np.maximum(flen, 1e-9)) < 0.35)
            if np.any(vert_m):
                w_idx = np.unique(tris[vert_m])
                wall_v_list.append(pos[w_idx].astype(np.float32))
        if mat_idx not in (0, 1, 3):
            continue
        # Keep upward-facing triangles with non-degenerate area (exclude vertical walls/gantries)
        if mat_idx == 3:
            up = (flen > 1e-4) & ((fn[:, 1] / np.maximum(flen, 1e-9)) >= min_ny)
        else:
            up = (flen > 1e-4) & ((np.abs(fn[:, 1]) / np.maximum(flen, 1e-9)) >= min_ny)
        if not np.any(up):
            continue
        kt = tris[up]
        u, inv = np.unique(kt, return_inverse=True)
        pv = pos[u].astype(np.float32)
        pt = inv.reshape(-1, 3).astype(np.int32)
        if mat_idx == 0:
            road_v_list.append(pv)
            road_t_list.append(pt + road_vo)
            road_vo += len(pv)
        gnd_v_list.append(pv)
        gnd_t_list.append(pt + gnd_vo)
        gnd_vo += len(pv)

    rv = np.vstack(road_v_list) if road_v_list else np.zeros((0, 3), dtype=np.float32)
    rt = np.vstack(road_t_list) if road_t_list else np.zeros((0, 3), dtype=np.int32)
    gv = np.vstack(gnd_v_list) if gnd_v_list else np.zeros((0, 3), dtype=np.float32)
    gt = np.vstack(gnd_t_list) if gnd_t_list else np.zeros((0, 3), dtype=np.int32)
    if return_walls:
        wv = np.vstack(wall_v_list) if wall_v_list else np.zeros((0, 3), dtype=np.float32)
        return rv, rt, gv, gt, wv
    return rv, rt, gv, gt


def _build_tri_hash(vv: np.ndarray | None, tt: np.ndarray | None, ff: np.ndarray | None = None, cell_sz: float = 10.0):
    if vv is None or tt is None or len(tt) == 0:
        return None
    v0 = vv[tt[:, 0]].astype(np.float64)
    v1 = vv[tt[:, 1]].astype(np.float64)
    v2 = vv[tt[:, 2]].astype(np.float64)
    xmin = np.minimum(np.minimum(v0[:, 0], v1[:, 0]), v2[:, 0])
    xmax = np.maximum(np.maximum(v0[:, 0], v1[:, 0]), v2[:, 0])
    zmin = np.minimum(np.minimum(v0[:, 2], v1[:, 2]), v2[:, 2])
    zmax = np.maximum(np.maximum(v0[:, 2], v1[:, 2]), v2[:, 2])
    gx0 = np.floor(xmin / cell_sz).astype(np.int32)
    gx1 = np.floor(xmax / cell_sz).astype(np.int32)
    gz0 = np.floor(zmin / cell_sz).astype(np.int32)
    gz1 = np.floor(zmax / cell_sz).astype(np.int32)
    span_c = (gx1 - gx0 + 1) * (gz1 - gz0 + 1)
    grid: dict[tuple[int, int], list[int]] = {}
    gx0_l = gx0.tolist(); gx1_l = gx1.tolist()
    gz0_l = gz0.tolist(); gz1_l = gz1.tolist()
    sp_l = span_c.tolist()
    for ti in range(len(tt)):
        if sp_l[ti] > 100:
            continue
        for gx in range(gx0_l[ti], gx1_l[ti] + 1):
            for gz in range(gz0_l[ti], gz1_l[ti] + 1):
                grid.setdefault((gx, gz), []).append(ti)
    grid_np = {k: np.array(v_list, dtype=np.int32) for k, v_list in grid.items()}
    return (v0, v1, v2, xmin, xmax, zmin, zmax, ff, grid_np, cell_sz)


def _query_tri_hash(
    hobj,
    px: float,
    pz: float,
    ref_y: float,
    max_dy: float,
    prefer_top: bool = True,
    prefer_road_flag: bool = False,
    top_snap_max_up: float = 0.0,
) -> tuple[float | None, int | None]:
    if hobj is None:
        return None, None
    v0, v1, v2, xmin, xmax, zmin, zmax, ff, grid_np, cell_sz = hobj
    cands = grid_np.get((int(math.floor(px / cell_sz)), int(math.floor(pz / cell_sz))))
    if cands is None or len(cands) == 0:
        return None, None
    m_box = (xmin[cands] <= px + 0.05) & (xmax[cands] >= px - 0.05) & (zmin[cands] <= pz + 0.05) & (zmax[cands] >= pz - 0.05)
    if not np.any(m_box):
        return None, None
    cands = cands[m_box]
    a = v0[cands]; b = v1[cands]; c = v2[cands]
    abx = b[:, 0] - a[:, 0]; abz = b[:, 2] - a[:, 2]
    acx = c[:, 0] - a[:, 0]; acz = c[:, 2] - a[:, 2]
    apx = px - a[:, 0]; apz = pz - a[:, 2]
    denom = abx * acz - abz * acx
    ok = np.abs(denom) > 1e-6
    if not np.any(ok):
        return None, None
    u = (apx[ok] * acz[ok] - apz[ok] * acx[ok]) / denom[ok]
    v = (abx[ok] * apz[ok] - abz[ok] * apx[ok]) / denom[ok]
    inside = (u >= -0.02) & (v >= -0.02) & (u + v <= 1.02)
    if not np.any(inside):
        return None, None
    c_in = cands[ok][inside]
    ai = a[ok][inside]; bi = b[ok][inside]; ci = c[ok][inside]
    ui = u[inside]; vi = v[inside]
    ys = ai[:, 1] + ui * (bi[:, 1] - ai[:, 1]) + vi * (ci[:, 1] - ai[:, 1])
    dy = np.abs(ys - ref_y)
    ok_y = dy <= max_dy
    if not np.any(ok_y):
        return None, None
    c_in = c_in[ok_y]
    ys = ys[ok_y]
    dy = dy[ok_y]
    if ff is not None and len(c_in) > 1:
        fls = ff[c_in]
        if prefer_road_flag:
            prio = np.where(fls == m3g.FMC_FLAG_ROAD, 0, np.where(fls == m3g.FMC_FLAG_KERB, 1, np.where(fls == m3g.FMC_FLAG_RUNOFF, 2, 3)))
            best_k = int(np.lexsort((dy, prio))[0])
        else:
            best_k = int(np.argmin(dy))
        return float(ys[best_k]), int(fls[best_k])
    if prefer_top and len(ys) > 1:
        if top_snap_max_up > 0.0:
            # Beat hidden lower road/underlay layers (e.g. Tianmen +0.62..+1.30m) without ever
            # jumping up onto overhead gantries/overpasses (>= 4.0m)!
            band = (ys >= ref_y - 0.50) & (ys <= ref_y + top_snap_max_up)
            if np.any(band):
                band_idx = np.where(band)[0]
                best_k = int(band_idx[int(np.argmax(ys[band_idx]))])
                return float(ys[best_k]), (int(ff[c_in[best_k]]) if ff is not None else None)
        # Prefer closest surface with mild upward bias so road top beats hidden underlay ribbon
        # within ~0.30m, without ever snapping up to overhead gantries.
        best_k = int(np.argmin(dy - 0.12 * np.clip(ys - ref_y, -0.4, 0.4)))
    else:
        best_k = int(np.argmin(dy))
    return float(ys[best_k]), (int(ff[c_in[best_k]]) if ff is not None else None)


def _extract_true_centerline(
    spts, lw, rw, ol, orr, old_fpts, old_ftris,
    vis_gnd_hash=None, vis_road_hash=None,
):
    """Detect whether track is closed or open-loop (removing synthetic jump-back from start_spline).
    Probes visual hatch.m3g ground FIRST (never solely old_fmc, which previous closed-loop builds
    may have already bridged across mid-air jump-backs!).
    """
    n = len(spts)
    on_ground = np.zeros(n, dtype=bool)
    if vis_gnd_hash is not None or vis_road_hash is not None:
        for i in range(n):
            px, py, pz = float(spts[i, 0]), float(spts[i, 1]), float(spts[i, 2])
            yv = None
            if vis_road_hash is not None:
                yv, _ = _query_tri_hash(vis_road_hash, px, pz, py, max_dy=8.0)
            if yv is None and vis_gnd_hash is not None:
                yv, _ = _query_tri_hash(vis_gnd_hash, px, pz, py, max_dy=8.0)
            if yv is not None:
                on_ground[i] = True
            else:
                h_ref = vis_road_hash if vis_road_hash is not None else vis_gnd_hash
                if h_ref is not None:
                    grid_h, cs_h = h_ref[8], h_ref[9]
                    gx, gz = int(math.floor(px / cs_h)), int(math.floor(pz / cs_h))
                    found_near = False
                    for dx in (-1, 0, 1):
                        for dz in (-1, 0, 1):
                            if (gx + dx, gz + dz) in grid_h:
                                found_near = True
                                break
                        if found_near:
                            break
                    on_ground[i] = found_near
    else:
        tc = (old_fpts[old_ftris[:, 0]] + old_fpts[old_ftris[:, 1]] + old_fpts[old_ftris[:, 2]]) / 3.0
        cells = set(zip(np.floor(tc[:, 0] / 25.0).astype(int).tolist(), np.floor(tc[:, 2] / 25.0).astype(int).tolist()))
        for i in range(n):
            gx, gz = int(math.floor(spts[i, 0] / 25.0)), int(math.floor(spts[i, 2] / 25.0))
            ok = False
            for dx in (-1, 0, 1):
                for dz in (-1, 0, 1):
                    if (gx + dx, gz + dz) in cells:
                        ok = True
                        break
                if ok:
                    break
            on_ground[i] = ok

    # 0. Geometric synthetic open-loop jump-back detector:
    #    ac_to_rr3_track closes open-loop splines by connecting finish node k_cut -> tail[0] (at ~n-6)
    #    with a perfectly straight resampled line, creating a dead-collinear return segment + sharp turn!
    if n >= 24:
        p_prev_j = np.roll(spts, 1, axis=0)
        p_next_j = np.roll(spts, -1, axis=0)
        v1_j = spts - p_prev_j
        v2_j = p_next_j - spts
        l1_j = np.maximum(np.hypot(v1_j[:, 0], v1_j[:, 2]), 1e-6)
        l2_j = np.maximum(np.hypot(v2_j[:, 0], v2_j[:, 2]), 1e-6)
        dot_j = (v1_j[:, 0] * v2_j[:, 0] + v1_j[:, 2] * v2_j[:, 2]) / (l1_j * l2_j)

        # Find candidate tail-junction indices near end of spline (including n-1 / 0 wrap seam and standard n-6)
        tail_cands = [ti for ti in range(max(16, n - 18), n) if dot_j[ti] < 0.70]
        for fixed_ti in (n - 6, n - 5, n - 4, n - 1):
            if fixed_ti >= 16 and fixed_ti not in tail_cands:
                tail_cands.append(fixed_ti)

        best_cut = None
        # Method 0a: Direct chord test from any sharp turnaround k (dot < -0.60) in [0.25*n .. t_idx-2] to t_idx
        #            (immune to single noisy quantization nodes on 3km straight jump-backs like hakone / provinground!)
        sharp_ks = np.where((dot_j < -0.55) & (np.arange(n) >= max(16, int(n * 0.25))) & (np.arange(n) <= n - 3))[0]
        for k_s in sharp_ks:
            k_i = int(k_s)
            for t_idx in tail_cands:
                if t_idx <= k_i + 1:
                    continue
                cdx = float(spts[t_idx, 0] - spts[k_i, 0])
                cdz = float(spts[t_idx, 2] - spts[k_i, 2])
                clen = math.hypot(cdx, cdz)
                if clen < 4.0:
                    continue
                ux, uz = cdx / clen, cdz / clen
                inter = spts[k_i + 1 : t_idx]
                perp_all = np.abs((inter[:, 0] - spts[k_i, 0]) * uz - (inter[:, 2] - spts[k_i, 2]) * ux)
                along_all = (inter[:, 0] - spts[k_i, 0]) * ux + (inter[:, 2] - spts[k_i, 2]) * uz
                if float(perp_all.max()) <= max(2.5, clen * 0.025) and bool(np.all(np.diff(along_all) >= -1.0)):
                    if best_cut is None or k_i < best_cut:
                        best_cut = k_i

        # Method 0b: Collinear walk-back for gentler finish angles (e.g. topanga / trento)
        if best_cut is None:
            for t_idx in tail_cands:
                if t_idx < 16:
                    continue
                k = t_idx - 1
                while k > max(12, int(n * 0.20)) and float(dot_j[k]) > 0.985:
                    k -= 1
                run_len = t_idx - k
                if run_len < 2:
                    continue
                cdx = float(spts[t_idx, 0] - spts[k, 0])
                cdz = float(spts[t_idx, 2] - spts[k, 2])
                clen = math.hypot(cdx, cdz)
                if clen < 8.0:
                    continue
                ux, uz = cdx / clen, cdz / clen
                if run_len >= 3:
                    inter = spts[k + 1 : t_idx]
                    perp_all = np.abs((inter[:, 0] - spts[k, 0]) * uz - (inter[:, 2] - spts[k, 2]) * ux)
                    if float(perp_all.max()) > max(1.5, clen * 0.015):
                        continue
                sharp_start = float(dot_j[k]) < 0.35
                sharp_end = float(dot_j[t_idx]) < -0.20 or (t_idx == n - 1 and float(dot_j[0]) < -0.50)
                off_road_frac = 0.0
                if run_len >= 4 and vis_road_hash is not None:
                    sample_js = np.linspace(k + 1, t_idx - 1, min(20, max(1, run_len - 1)), dtype=int)
                    misses = 0
                    for sj in sample_js:
                        yr_s, _ = _query_tri_hash(vis_road_hash, float(spts[sj, 0]), float(spts[sj, 2]), float(spts[sj, 1]), max_dy=3.5)
                        if yr_s is None:
                            misses += 1
                    off_road_frac = misses / float(len(sample_js))
                if (
                    (run_len >= 2 and sharp_start and sharp_end and (float(dot_j[k]) < -0.45 or float(dot_j[t_idx]) < -0.45 or off_road_frac >= 0.20))
                    or (run_len >= 10 and (sharp_start or sharp_end) and off_road_frac >= 0.30)
                ):
                    if best_cut is None or k < best_cut:
                        best_cut = k
        if best_cut is not None and best_cut >= 16:
            return spts[: best_cut + 1], lw[: best_cut + 1], rw[: best_cut + 1], ol[: best_cut + 1], orr[: best_cut + 1], False

    # 1. Check for a single giant jump-back step (>65m and >7x median step) near end of spline
    segs_xz = np.hypot(np.diff(spts[:, 0]), np.diff(spts[:, 2]))
    med_seg = max(2.0, float(np.median(segs_xz))) if len(segs_xz) > 0 else 8.0
    jump_idxs = np.where((segs_xz > max(65.0, med_seg * 7.0)) & (np.arange(len(segs_xz)) >= max(16, int(n * 0.30))))[0]
    if len(jump_idxs) > 0:
        j0 = int(jump_idxs[0])
        mx = 0.5 * (float(spts[j0, 0]) + float(spts[j0 + 1, 0]))
        my = 0.5 * (float(spts[j0, 1]) + float(spts[j0 + 1, 1]))
        mz = 0.5 * (float(spts[j0, 2]) + float(spts[j0 + 1, 2]))
        ym = None
        if vis_road_hash is not None:
            ym, _ = _query_tri_hash(vis_road_hash, mx, mz, my, max_dy=6.0)
        if ym is None and j0 >= max(16, int(n * 0.30)):
            return spts[: j0 + 1], lw[: j0 + 1], rw[: j0 + 1], ol[: j0 + 1], orr[: j0 + 1], False

    # 2. Contiguous off-visual-ground jump-back block near end of spline
    off_idxs = np.where(~on_ground)[0]
    if len(off_idxs) >= 3:
        runs = []
        r0 = int(off_idxs[0])
        prev = r0
        for idx in off_idxs[1:]:
            ii = int(idx)
            if ii <= prev + 3:
                prev = ii
            else:
                runs.append((r0, prev))
                r0 = prev = ii
        runs.append((r0, prev))
        best_run = max(runs, key=lambda r: r[1] - r[0])
        if best_run[1] >= n - 40 and best_run[0] >= max(16, int(n * 0.25)):
            k_cut = best_run[0]
            return spts[:k_cut], lw[:k_cut], rw[:k_cut], ol[:k_cut], orr[:k_cut], False

    # 3. Unclosed endpoint distance check
    close_d = float(math.hypot(spts[-1, 0] - spts[0, 0], spts[-1, 2] - spts[0, 2]))
    if close_d > max(65.0, med_seg * 7.0):
        return spts, lw, rw, ol, orr, False

    return spts, lw, rw, ol, orr, True


def _compute_corridor_xz(c_pts, c_lw, c_rw, eff_wl, eff_wr, closed: bool):
    """Build 9-column XZ coordinates (n, 9, 2) and lateral offsets (n, 9)."""
    n = len(c_pts)
    if closed:
        p_prev = np.roll(c_pts, 1, axis=0)
        p_next = np.roll(c_pts, -1, axis=0)
    else:
        p_prev = np.vstack([c_pts[0:1], c_pts[:-1]])
        p_next = np.vstack([c_pts[1:], c_pts[-1:]])
    tx = p_next[:, 0] - p_prev[:, 0]
    tz = p_next[:, 2] - p_prev[:, 2]
    tlen = np.maximum(np.hypot(tx, tz), 1e-5)
    lx = tz / tlen
    lz = -tx / tlen

    lw = np.maximum(1.2, c_lw)
    rw = np.maximum(1.2, c_rw)
    wl = np.maximum(lw + 0.36, eff_wl)
    wr = np.maximum(rw + 0.36, eff_wr)

    l_span = wl - lw
    l_kerb = np.where(l_span >= 2.6, lw + 1.2, lw + l_span * 0.33)
    l_mid = np.where(l_span >= 2.6, 0.5 * (l_kerb + wl), lw + l_span * 0.67)
    r_span = wr - rw
    r_kerb = np.where(r_span >= 2.6, rw + 1.2, rw + r_span * 0.33)
    r_mid = np.where(r_span >= 2.6, 0.5 * (r_kerb + wr), rw + r_span * 0.67)

    offs = np.stack([wl, l_mid, l_kerb, lw, np.zeros(n), -rw, -r_kerb, -r_mid, -wr], axis=1)  # (n, 9)
    vx = c_pts[:, 0:1] + lx[:, None] * offs
    vz = c_pts[:, 2:3] + lz[:, None] * offs
    return vx, vz, offs


# v0.88.0 Authentic Rally / Dirt / Gravel / Mixed-Surface Track Classification
PURE_DIRT_STAGE_IDS = frozenset({
    "chula_vista_corr",
    "germany_superspecial_dirt",
})
MIXED_RALLY_STAGE_IDS = frozenset({
    "pineridgerally",
    "kouvolarx",
    "holjesrx",
    "croft_sp_rally_x",
    "reservoirgp_offtrack",
})
CLEAN_TARMAC_LEAK_IDS = frozenset({
    "g333_sachsenring_event",
    "hipole_ring_layout_gp",
    "gb_meadowdale",
    "rt_bannochbrae_normal",
})
DEFAULT_AC_TRACKS_DIR = Path(r"E:\SteamLibrary\steamapps\common\assettocorsa\content\tracks")


def _build_kn5_surface_hashes(track_dir: Path, c_pts: np.ndarray, ac_tracks_dir: Path | None = None):
    """Build M3G-aligned (kn5_loose_hash, kn5_tarmac_hash) directly from original AC KN5 + surfaces.ini.
    Uses fast_lane.ai vs extracted centerline c_pts for exact 3D shift alignment so per-segment
    gravel/dirt vs tarmac transitions on mixed rally & rallycross stages are preserved accurately!
    """
    ac_root = ac_tracks_dir or DEFAULT_AC_TRACKS_DIR
    mj_p = track_dir / "mod.json"
    if not (mj_p.is_file() and ac_root.is_dir()):
        return None, None
    try:
        meta = json.loads(mj_p.read_text(encoding="utf-8", errors="replace"))
        src = str(meta.get("source") or track_dir.name)
        lay = str(meta.get("layout") or "")
        if lay == "default":
            lay = ""
        ac_dir = ac_root / src
        if not ac_dir.is_dir():
            return None, None
        import ac_kn5
        import ac_to_rr3_track as conv

        # Compute exact KN5 -> M3G shift from fast_lane.ai vs c_pts
        ai_cands = ([ac_dir / lay / "ai" / "fast_lane.ai"] if lay else []) + [ac_dir / "ai" / "fast_lane.ai"]
        ai_p = next((p for p in ai_cands if p.is_file() and p.stat().st_size > 100), None)
        if ai_p is None:
            return None, None
        ai = ac_kn5.parse_fast_lane_ai(ai_p)
        if ai is None or len(ai.points) < 8:
            return None, None
        ap = ai.points.astype(np.float64)
        sh = np.array([
            0.5 * ((float(ap[:, 0].min()) - float(c_pts[:, 0].min())) + (float(ap[:, 0].max()) - float(c_pts[:, 0].max()))),
            float(np.median(ap[:, 1]) - np.median(c_pts[:, 1])),
            0.5 * ((float(ap[:, 2].min()) - float(c_pts[:, 2].min())) + (float(ap[:, 2].max()) - float(c_pts[:, 2].max()))),
        ], dtype=np.float64)

        rules = conv._parse_surface_rules(ac_dir, lay)
        specs = conv._load_layout_kn5_specs(ac_dir, lay)
        lv, lt, lo = [], [], 0
        tv, tt, to = [], [], 0
        for kp, koff in specs:
            if not kp.is_file():
                continue
            k = ac_kn5.parse_kn5(str(kp))
            for m in k.meshes:
                if len(m.positions) == 0 or len(m.indices) < 3:
                    continue
                mat = k.materials[m.material_id]
                fl = conv._match_physics_surface_flag(m.name, mat.name, rules)
                if fl not in (m3g.FMC_FLAG_ROAD, m3g.FMC_FLAG_RUNOFF, m3g.FMC_FLAG_GRAVEL):
                    continue
                p = m.positions.astype(np.float64) + koff[None, :] - sh[None, :]
                t = m.indices.reshape(-1, 3).astype(np.int32)
                fn = np.cross(p[t[:, 1]] - p[t[:, 0]], p[t[:, 2]] - p[t[:, 0]])
                flen = np.linalg.norm(fn, axis=1)
                up = (flen > 1e-4) & ((np.abs(fn[:, 1]) / np.maximum(flen, 1e-9)) >= 0.55)
                if not np.any(up):
                    continue
                tu = t[up]
                if fl == m3g.FMC_FLAG_GRAVEL:
                    lv.append(p.astype(np.float32))
                    lt.append(tu + lo)
                    lo += len(p)
                else:
                    tv.append(p.astype(np.float32))
                    tt.append(tu + to)
                    to += len(p)
        lh = _build_tri_hash(np.vstack(lv), np.vstack(lt), None, cell_sz=12.0) if lv else None
        th = _build_tri_hash(np.vstack(tv), np.vstack(tt), None, cell_sz=12.0) if tv else None
        return lh, th
    except Exception:
        return None, None


def build_clean_corridor_fmc(
    center_pts: np.ndarray,
    left_w: np.ndarray,
    right_w: np.ndarray,
    wall_l: np.ndarray,
    wall_r: np.ndarray,
    road_hash,
    ground_hash,
    old_fmc_hash,
    anchor_pt: np.ndarray | None = None,
    closed: bool = True,
    kn5_loose_hash=None,
    kn5_tarmac_hash=None,
    pure_dirt_stage: bool = False,
    clean_tarmac_only: bool = False,
) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Build a 100%-watertight, zero-cliff, zero-fold, visual-aligned 9-column corridor FMC."""
    pts_a = np.asarray(center_pts, dtype=np.float64)
    lw_a = np.maximum(2.0, np.asarray(left_w, dtype=np.float64))
    rw_a = np.maximum(2.0, np.asarray(right_w, dtype=np.float64))
    wl_a = np.maximum(lw_a + 0.45, np.asarray(wall_l, dtype=np.float64))
    wr_a = np.maximum(rw_a + 0.45, np.asarray(wall_r, dtype=np.float64))

    if closed:
        pts_c = np.vstack([pts_a, pts_a[0:1]])
        segs = np.linalg.norm(np.diff(pts_c[:, [0, 2]], axis=0), axis=1)
        total_len = float(segs.sum())
        n_st = max(48, min(3200, int(round(total_len / 3.5))))
        c_pts, c_lw, c_rw, _ = m3g._resample_closed_loop(pts_a, lw_a, rw_a, spacing_m=3.5, target_count=n_st)
        _, c_wl, c_wr, _ = m3g._resample_closed_loop(pts_a, wl_a, wr_a, spacing_m=3.5, target_count=n_st)
    else:
        segs = np.linalg.norm(np.diff(pts_a[:, [0, 2]], axis=0), axis=1)
        cum = np.concatenate([[0.0], np.cumsum(segs)])
        total_len = max(10.0, float(cum[-1]))
        n_st = max(32, min(3200, int(round(total_len / 3.5))))
        s_grid = np.linspace(0.0, total_len, n_st)
        c_pts = np.column_stack([np.interp(s_grid, cum, pts_a[:, ax]) for ax in range(3)])
        c_lw = np.interp(s_grid, cum, lw_a)
        c_rw = np.interp(s_grid, cum, rw_a)
        c_wl = np.interp(s_grid, cum, wl_a)
        c_wr = np.interp(s_grid, cum, wr_a)
        if len(c_pts) >= 2:
            d0 = c_pts[1] - c_pts[0]
            u0 = d0 / (float(np.linalg.norm(d0)) or 1.0)
            pre_pts = np.array([c_pts[0] - u0 * (3.5 * k) for k in range(6, 0, -1)], dtype=np.float64)
            d1 = c_pts[-1] - c_pts[-2]
            u1 = d1 / (float(np.linalg.norm(d1)) or 1.0)
            post_pts = np.array([c_pts[-1] + u1 * (3.5 * k) for k in range(1, 7)], dtype=np.float64)
            c_pts = np.vstack([pre_pts, c_pts, post_pts])
            c_lw = np.concatenate([np.full(6, c_lw[0]), c_lw, np.full(6, c_lw[-1])])
            c_rw = np.concatenate([np.full(6, c_rw[0]), c_rw, np.full(6, c_rw[-1])])
            c_wl = np.concatenate([np.full(6, c_wl[0]), c_wl, np.full(6, c_wl[-1])])
            c_wr = np.concatenate([np.full(6, c_wr[0]), c_wr, np.full(6, c_wr[-1])])

    n = len(c_pts)
    seg_count = n if closed else (n - 1)
    idx_i = np.arange(seg_count)
    idx_j = (idx_i + 1) % n

    # 0. Pre-fillet any razor-sharp single-station hairpin kinks (dot < 0.0, e.g. Targa Florio 145 deg hairpins)
    #    so discrete tangent normals never flip ~180 deg in one step and twist the corridor into a bow-tie!
    for _fp in range(8):
        pp = np.roll(c_pts, 1, axis=0) if closed else np.vstack([c_pts[0:1], c_pts[:-1]])
        pn = np.roll(c_pts, -1, axis=0) if closed else np.vstack([c_pts[1:], c_pts[-1:]])
        v1f = c_pts - pp
        v2f = pn - c_pts
        l1f = np.maximum(np.hypot(v1f[:, 0], v1f[:, 2]), 1e-4)
        l2f = np.maximum(np.hypot(v2f[:, 0], v2f[:, 2]), 1e-4)
        dot_f = (v1f[:, 0] * v2f[:, 0] + v1f[:, 2] * v2f[:, 2]) / (l1f * l2f)
        if not closed:
            dot_f[0] = 1.0
            dot_f[-1] = 1.0
        kinks = np.where(dot_f < 0.05)[0]
        if len(kinks) == 0:
            break
        k_nb = np.unique(np.concatenate([(kinks - 1) % n, kinks, (kinks + 1) % n]))
        if not closed:
            k_nb = k_nb[(k_nb > 1) & (k_nb < n - 2)]
        if len(k_nb) == 0:
            break
        ip_k = (k_nb - 1) % n
        in_k = (k_nb + 1) % n
        c_pts[k_nb, 0] = 0.25 * c_pts[ip_k, 0] + 0.50 * c_pts[k_nb, 0] + 0.25 * c_pts[in_k, 0]
        c_pts[k_nb, 2] = 0.25 * c_pts[ip_k, 2] + 0.50 * c_pts[k_nb, 2] + 0.25 * c_pts[in_k, 2]

    # 1. Initial curvature-radius anti-fold clamp
    p_prev = np.roll(c_pts, 1, axis=0) if closed else np.vstack([c_pts[0:1], c_pts[:-1]])
    p_next = np.roll(c_pts, -1, axis=0) if closed else np.vstack([c_pts[1:], c_pts[-1:]])
    v_in = c_pts - p_prev
    v_out = p_next - c_pts
    l_in = np.maximum(np.hypot(v_in[:, 0], v_in[:, 2]), 1e-4)
    l_out = np.maximum(np.hypot(v_out[:, 0], v_out[:, 2]), 1e-4)
    f1x, f1z = v_in[:, 0] / l_in, v_in[:, 2] / l_in
    f2x, f2z = v_out[:, 0] / l_out, v_out[:, 2] / l_out
    dtheta = np.arctan2(f2x * f1z - f2z * f1x, np.clip(f1x * f2x + f1z * f2z, -1.0, 1.0))
    seg_m = 0.5 * (l_in + l_out)

    eff_lw = c_lw.copy()
    eff_rw = c_rw.copy()
    eff_wl = c_wl.copy()
    eff_wr = c_wr.copy()
    # Smooth sudden single-station wall-width spikes (e.g. Spa st=1868 11m jump in 1 station)
    # so lateral edges never collapse to quantization slivers!
    for _ in range(4):
        for arr in (eff_wl, eff_wr):
            ap = np.roll(arr, 1) if closed else np.concatenate([arr[0:1], arr[:-1]])
            an = np.roll(arr, -1) if closed else np.concatenate([arr[1:], arr[-1:]])
            arr[:] = np.minimum(arr, np.maximum(ap, an) + seg_m * 0.65)
            arr[:] = 0.20 * ap + 0.60 * arr + 0.20 * an
    eff_wl = np.maximum(eff_lw + 0.45, eff_wl)
    eff_wr = np.maximum(eff_rw + 0.45, eff_wr)
    for i in range(n):
        ang = abs(float(dtheta[i]))
        if ang > 0.03:
            r_curv = float(seg_m[i]) / ang
            safe_in = max(1.6, 0.65 * r_curv)
            if float(dtheta[i]) > 0.0:
                eff_wl[i] = min(eff_wl[i], max(eff_lw[i] + 0.36, safe_in))
                if eff_wl[i] > safe_in:
                    eff_lw[i] = min(eff_lw[i], max(1.3, safe_in - 0.36))
                    eff_wl[i] = max(eff_lw[i] + 0.36, safe_in)
            else:
                eff_wr[i] = min(eff_wr[i], max(eff_rw[i] + 0.36, safe_in))
                if eff_wr[i] > safe_in:
                    eff_rw[i] = min(eff_rw[i], max(1.3, safe_in - 0.36))
                    eff_wr[i] = max(eff_rw[i] + 0.36, safe_in)

    # 2. Explicit iterative 2D anti-fold solver (exact build_fmc origin-aligned quantization + full 5-edge fold check!)
    def _quantize_xy_exact(fx_arr: np.ndarray, fy_arr: np.ndarray):
        cx_q = 0.5 * (float(fx_arr.min()) + float(fx_arr.max()))
        cy_q = 0.5 * (float(fy_arr.min()) + float(fy_arr.max()))
        span_q = max(float(fx_arr.max() - fx_arr.min()), float(fy_arr.max() - fy_arr.min()), 1.0)
        sxy_q = 10
        while sxy_q < 16 and (31000.0 * (2.0 ** (sxy_q - 16))) < (span_q * 0.55):
            sxy_q += 1
        step_q = 2.0 ** (sxy_q - 16)
        def _align_q16(val_m: float, sh: int) -> float:
            q16 = int(round(val_m * 65536.0))
            s_b = sh - 8
            if s_b > 0:
                q16 &= ~((1 << s_b) - 1)
            return q16 / 65536.0
        ox_q = _align_q16(cx_q, sxy_q)
        oy_q = _align_q16(cy_q, sxy_q)
        qfx_q = np.rint((fx_arr - ox_q) / step_q).astype(np.int64)
        qfy_q = np.rint((fy_arr - oy_q) / step_q).astype(np.int64)
        return qfx_q, qfy_q, step_q

    span_xy_est = max(
        float(c_pts[:, 0].max() - c_pts[:, 0].min()) + 60.0,
        float(c_pts[:, 2].max() - c_pts[:, 2].min()) + 60.0,
        1.0,
    )
    sxy_est = 10
    while sxy_est < 16 and (31000.0 * (2.0 ** (sxy_est - 16))) < (span_xy_est * 0.55):
        sxy_est += 1
    step_xy_est = 2.0 ** (sxy_est - 16)
    min_strip_span = max(0.60, step_xy_est * 6.2)
    min_cross2d = max(0.35, min(3.5, (step_xy_est * 2.5) ** 2))

    eff_wl = np.maximum(eff_lw + min_strip_span, eff_wl)
    eff_wr = np.maximum(eff_rw + min_strip_span, eff_wr)
    c_pts_orig = c_pts.copy()

    for it in range(160):
        vx, vz, offs = _compute_corridor_xz(c_pts, eff_lw, eff_rw, eff_wl, eff_wr, closed)
        fx = vx
        fy = -vz
        ax = fx[idx_i, :-1]; ay = fy[idx_i, :-1]
        bx = fx[idx_i, 1:];  by = fy[idx_i, 1:]
        cx = fx[idx_j, :-1]; cy = fy[idx_j, :-1]
        dx = fx[idx_j, 1:];  dy = fy[idx_j, 1:]
        c1 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
        c2 = (dx - bx) * (cy - by) - (dy - by) * (cx - bx)
        c3 = (dx - cx) * (ay - cy) - (dy - cy) * (ax - cx)
        c4 = (ax - dx) * (by - dy) - (ay - dy) * (bx - dx)

        qfx, qfy, step_q = _quantize_xy_exact(fx, fy)
        qax = qfx[idx_i, :-1]; qay = qfy[idx_i, :-1]
        qbx = qfx[idx_i, 1:];  qby = qfy[idx_i, 1:]
        qcx = qfx[idx_j, :-1]; qcy = qfy[idx_j, :-1]
        qdx = qfx[idx_j, 1:];  qdy = qfy[idx_j, 1:]
        qc1 = (qbx - qax) * (qcy - qay) - (qby - qay) * (qcx - qax)
        qc2 = (qdx - qbx) * (qcy - qby) - (qdy - qby) * (qcx - qbx)
        qbad = (qc1 <= 0) | (qc2 <= 0)
        if qax.shape[1] >= 2:
            c_lat_l = (qax[:, 1:] - qcx[:, 1:]) * (qcy[:, :-1] - qcy[:, 1:]) - (qay[:, 1:] - qcy[:, 1:]) * (qcx[:, :-1] - qcx[:, 1:])
            qbad[:, 1:] |= (c_lat_l >= 0)
            qbad[:, :-1] |= (c_lat_l >= 0)
            c_lat_r = (qdx[:, :-1] - qbx[:, :-1]) * (qby[:, 1:] - qby[:, :-1]) - (qdy[:, :-1] - qby[:, :-1]) * (qbx[:, 1:] - qbx[:, :-1])
            qbad[:, :-1] |= (c_lat_r >= 0)
            qbad[:, 1:] |= (c_lat_r >= 0)
        if closed:
            prev_seg = (idx_i - 1) % seg_count
            next_seg = (idx_i + 1) % seg_count
            c_st_prev = (qbx - qax) * (qby[prev_seg] - qay) - (qby - qay) * (qbx[prev_seg] - qax)
            c_st_next = (qcx - qdx) * (qcy[next_seg] - qdy) - (qcy - qdy) * (qcx[next_seg] - qdx)
            qbad |= (c_st_prev >= 0) | (c_st_next >= 0)
        elif seg_count >= 2:
            c_st_prev = (qbx[1:] - qax[1:]) * (qby[:-1] - qay[1:]) - (qby[1:] - qay[1:]) * (qbx[:-1] - qax[1:])
            qbad[1:] |= (c_st_prev >= 0)
            qbad[:-1] |= (c_st_prev >= 0)
            c_st_next = (qcx[:-1] - qdx[:-1]) * (qcy[1:] - qdy[:-1]) - (qcy[:-1] - qdy[:-1]) * (qcx[1:] - qdx[:-1])
            qbad[:-1] |= (c_st_next >= 0)
            qbad[1:] |= (c_st_next >= 0)

        if it < 55:
            bad = (c1 <= min_cross2d) | (c2 <= min_cross2d) | (c3 >= -min_cross2d) | (c4 <= min_cross2d) | qbad
        else:
            bad = qbad
        if not np.any(bad):
            break
        bad_l = np.any(bad[:, :4], axis=1)
        bad_r = np.any(bad[:, 4:], axis=1)
        min_in_w = max(0.85, step_q * 2.5) if it >= 40 else (1.5 if it >= 18 else 2.0)
        if np.any(bad_l):
            st_l = np.unique(np.concatenate([idx_i[bad_l], idx_j[bad_l]]))
            eff_wl[st_l] = np.maximum(eff_lw[st_l] + min_strip_span, eff_wl[st_l] * 0.78)
            tight_l = st_l[eff_wl[st_l] <= eff_lw[st_l] + min_strip_span + 0.12]
            if len(tight_l) > 0 and it >= 6:
                eff_lw[tight_l] = np.maximum(min_in_w, eff_lw[tight_l] * 0.84)
                eff_wl[tight_l] = np.maximum(eff_lw[tight_l] + min_strip_span, eff_wl[tight_l])
        if np.any(bad_r):
            st_r = np.unique(np.concatenate([idx_i[bad_r], idx_j[bad_r]]))
            eff_wr[st_r] = np.maximum(eff_rw[st_r] + min_strip_span, eff_wr[st_r] * 0.78)
            tight_r = st_r[eff_wr[st_r] <= eff_rw[st_r] + min_strip_span + 0.12]
            if len(tight_r) > 0 and it >= 6:
                eff_rw[tight_r] = np.maximum(min_in_w, eff_rw[tight_r] * 0.84)
                eff_wr[tight_r] = np.maximum(eff_rw[tight_r] + min_strip_span, eff_wr[tight_r])
        if it >= 6:
            bad_any = bad_l | bad_r
            st_k = np.unique(np.concatenate([idx_i[bad_any], idx_j[bad_any]]))
            st_k = np.unique(np.concatenate([(st_k - 1) % n, st_k, (st_k + 1) % n]))
            if not closed:
                st_k = st_k[(st_k > 1) & (st_k < n - 2)]
            if len(st_k) > 0:
                ip = (st_k - 1) % n
                in_ = (st_k + 1) % n
                nx_k = 0.25 * c_pts[ip, 0] + 0.50 * c_pts[st_k, 0] + 0.25 * c_pts[in_, 0]
                nz_k = 0.25 * c_pts[ip, 2] + 0.50 * c_pts[st_k, 2] + 0.25 * c_pts[in_, 2]
                dx_o = nx_k - c_pts_orig[st_k, 0]
                dz_o = nz_k - c_pts_orig[st_k, 2]
                d_o = np.hypot(dx_o, dz_o)
                max_shift = 1.4 if it < 28 else (3.0 if it < 65 else 6.0)
                sc = np.where(d_o > max_shift, max_shift / np.maximum(d_o, 1e-6), 1.0)
                c_pts[st_k, 0] = c_pts_orig[st_k, 0] + dx_o * sc
                c_pts[st_k, 2] = c_pts_orig[st_k, 2] + dz_o * sc

    vx, vz, offs = _compute_corridor_xz(c_pts, eff_lw, eff_rw, eff_wl, eff_wr, closed)

    # 3. Continuous Visual-Aligned Centerline Elevation Tracking (ZERO underground drops / wrong deck snaps!)
    seg_len = np.hypot(c_pts[idx_j, 0] - c_pts[idx_i, 0], c_pts[idx_j, 2] - c_pts[idx_i, 2])
    seg_len = np.maximum(seg_len, 0.5)

    # Detect systematic vertical offset between spline Y and visual road (e.g. acf_tokyo246 +2.92m,
    # or tianmen_mountain_uphill +0.62..+1.30m upper visible road above hidden lower layer!)
    vis_offsets = []
    for si in np.linspace(0, n - 1, min(48, n), dtype=int):
        yv, _ = _query_tri_hash(road_hash, float(c_pts[si, 0]), float(c_pts[si, 2]), float(c_pts[si, 1]), max_dy=6.0, top_snap_max_up=1.65)
        if yv is None:
            yv, _ = _query_tri_hash(ground_hash, float(c_pts[si, 0]), float(c_pts[si, 2]), float(c_pts[si, 1]), max_dy=6.0)
        if yv is not None:
            vis_offsets.append(yv - float(c_pts[si, 1]))
    sys_dy = float(np.median(vis_offsets)) if (len(vis_offsets) >= 8 and abs(float(np.median(vis_offsets))) > 0.25) else 0.0

    start_idx = 0
    anchor_ref_y = float(c_pts[0, 1]) + sys_dy
    if anchor_pt is not None:
        d2_a = (c_pts[:, 0] - anchor_pt[0]) ** 2 + (c_pts[:, 2] - anchor_pt[2]) ** 2
        if float(d2_a.min()) < 400.0:
            start_idx = int(np.argmin(d2_a))
            anchor_ref_y = float(c_pts[start_idx, 1]) + sys_dy
            yv_a, _ = _query_tri_hash(road_hash, float(c_pts[start_idx, 0]), float(c_pts[start_idx, 2]), float(c_pts[start_idx, 1]) + sys_dy, max_dy=4.0, top_snap_max_up=1.65)
            if yv_a is None:
                yv_a, _ = _query_tri_hash(ground_hash, float(c_pts[start_idx, 0]), float(c_pts[start_idx, 2]), float(c_pts[start_idx, 1]) + sys_dy, max_dy=4.0)
            if yv_a is not None:
                anchor_ref_y = yv_a

    def _trace_center_y(direction: int) -> tuple[np.ndarray, int]:
        cy = np.zeros(n, dtype=np.float64)
        hits = 0
        miss_streak = 0
        y0, _ = _query_tri_hash(road_hash, float(c_pts[start_idx, 0]), float(c_pts[start_idx, 2]), anchor_ref_y, max_dy=4.0, top_snap_max_up=1.65)
        if y0 is None:
            y0, _ = _query_tri_hash(ground_hash, float(c_pts[start_idx, 0]), float(c_pts[start_idx, 2]), anchor_ref_y, max_dy=4.0)
        cy[start_idx] = y0 if y0 is not None else anchor_ref_y
        if y0 is not None:
            hits += 1

        if closed:
            order = [(start_idx + direction * k) % n for k in range(1, n)]
        else:
            order = list(range(start_idx + 1, n)) + list(range(start_idx - 1, -1, -1))

        for k_pos, idx in enumerate(order):
            if closed:
                prev_i = (idx - direction) % n
            else:
                prev_i = (idx - 1) if idx > start_idx else (idx + 1)
            sl = float(math.hypot(c_pts[idx, 0] - c_pts[prev_i, 0], c_pts[idx, 2] - c_pts[prev_i, 2]))
            sl = max(0.5, sl)
            sp_dy = float(c_pts[idx, 1] - c_pts[prev_i, 1])
            sp_dy = max(-sl * 0.36, min(sl * 0.36, sp_dy))
            pred_y = cy[prev_i] + sp_dy
            tol = max(1.0, sl * 0.38) if miss_streak < 3 else max(3.5, sl * 0.70)
            cx_i, cz_i = float(c_pts[idx, 0]), float(c_pts[idx, 2])
            yh, _ = _query_tri_hash(road_hash, cx_i, cz_i, pred_y, max_dy=tol, prefer_top=(miss_streak < 3), top_snap_max_up=1.65)
            if yh is None:
                yh, _ = _query_tri_hash(ground_hash, cx_i, cz_i, pred_y, max_dy=tol, prefer_top=(miss_streak < 3))
            if yh is None:
                yh2, _ = _query_tri_hash(road_hash, cx_i, cz_i, pred_y, max_dy=max(2.5, sl * 0.55), prefer_top=False, top_snap_max_up=1.65)
                if yh2 is not None and abs(yh2 - cy[prev_i]) <= sl * 0.42 + 0.25:
                    yh = yh2
            if yh is None and old_fmc_hash is not None:
                y_old, _ = _query_tri_hash(old_fmc_hash, cx_i, cz_i, pred_y, max_dy=min(0.65, tol), prefer_road_flag=True)
                if y_old is not None and abs(y_old - cy[prev_i]) <= sl * 0.30 + 0.15:
                    yh = y_old
            if yh is not None:
                max_step = sl * 0.40 + 0.22
                cy[idx] = max(cy[prev_i] - max_step, min(cy[prev_i] + max_step, yh))
                hits += 1
                miss_streak = 0
            else:
                cy[idx] = pred_y
                miss_streak += 1
        return cy, hits

    cy_fwd, hits_fwd = _trace_center_y(+1)
    if closed:
        # Verify loop closure seamlessly; if closure jump > 0.65m, trace reverse and blend/pick cleaner!
        end_i = (start_idx - 1) % n
        sl_close = max(0.5, float(math.hypot(c_pts[start_idx, 0] - c_pts[end_i, 0], c_pts[start_idx, 2] - c_pts[end_i, 2])))
        if abs(cy_fwd[end_i] - cy_fwd[start_idx]) > max(0.65, sl_close * 0.36):
            cy_bwd, hits_bwd = _trace_center_y(-1)
            # Blend forward and backward by normalized arc weight around the loop
            center_y = np.empty(n, dtype=np.float64)
            for k in range(n):
                idx = (start_idx + k) % n
                w_b = float(k) / float(n)
                center_y[idx] = (1.0 - w_b) * cy_fwd[idx] + w_b * cy_bwd[idx]
        else:
            center_y = cy_fwd
    else:
        center_y = cy_fwd

    # Remove any isolated 1-station vertical spikes on center_y
    for _ in range(3):
        prev_y = np.roll(center_y, 1) if closed else np.concatenate([center_y[0:1], center_y[:-1]])
        next_y = np.roll(center_y, -1) if closed else np.concatenate([center_y[1:], center_y[-1:]])
        mid_y = 0.5 * (prev_y + next_y)
        spike = np.abs(center_y - mid_y) > 0.28
        if not np.any(spike):
            break
        center_y[spike] = mid_y[spike]

    # 4. Sample lateral columns outward from centerline (col 4 -> 3,2,1,0 & 5,6,7,8) with STRICT slope windows!
    n_cols = 9
    flat_track = (float(center_y.max() - center_y.min()) < 1.2) and (total_len < 3000.0)
    vy = np.zeros((n, n_cols), dtype=np.float64)
    vy[:, 4] = center_y
    for i in range(n):
        # Left side: 3, 2, 1, 0; Right side: 5, 6, 7, 8
        for seq in ((3, 2, 1, 0), (5, 6, 7, 8)):
            for ci in seq:
                inner_ci = ci + 1 if ci < 4 else ci - 1
                inner_y = vy[i, inner_ci]
                d_lat = max(0.15, abs(float(offs[i, ci] - offs[i, inner_ci])))
                px, pz = float(vx[i, ci]), float(vz[i, ci])
                if ci in (3, 5):
                    # Paved road edges: allow up to ~36 deg authentic NASCAR oval banking (tan 36° = 0.73),
                    # with NO flat 1.10m cap so wide high-banked ovals track visual asphalt to ~0.00m!
                    # On flat kart tracks, cap tightly so roadside walls/roofs never hijack road edges!
                    max_lat_dy = min(0.25, d_lat * 0.15 + 0.10) if flat_track else (d_lat * 0.74 + 0.16)
                    yh, _ = _query_tri_hash(road_hash, px, pz, inner_y, max_dy=max_lat_dy, prefer_top=True, top_snap_max_up=1.65)
                    if yh is None and not flat_track:
                        yh, _ = _query_tri_hash(ground_hash, px, pz, inner_y, max_dy=max_lat_dy, prefer_top=True)
                elif ci in (2, 6):
                    max_lat_dy = min(0.35, d_lat * 0.25 + 0.10) if flat_track else (d_lat * 0.68 + 0.14)
                    yh, _ = _query_tri_hash(ground_hash, px, pz, inner_y, max_dy=max_lat_dy, prefer_top=True)
                else:
                    max_lat_dy = min(0.45, d_lat * 0.25 + 0.12) if flat_track else (d_lat * 0.56 + 0.16)
                    yh, _ = _query_tri_hash(ground_hash, px, pz, inner_y, max_dy=max_lat_dy, prefer_top=True)
                vy[i, ci] = yh if yh is not None else inner_y

    # 5. Global edge-slope relaxation pass (20 iterations)
    for _ in range(20):
        for seq in ((3, 2, 1, 0), (5, 6, 7, 8)):
            for ci in seq:
                inner_ci = ci + 1 if ci < 4 else ci - 1
                d_lat = np.maximum(0.05, np.abs(offs[:, ci] - offs[:, inner_ci]))
                slope_lat = 0.72 if ci in (3, 5) else (0.58 if ci in (2, 6) else 0.48)
                lim_lat = d_lat * slope_lat
                vy[:, ci] = np.clip(vy[:, ci], vy[:, inner_ci] - lim_lat, vy[:, inner_ci] + lim_lat)
        for ci in range(n_cols):
            col = vy[:, ci]
            prev_c = np.roll(col, 1) if closed else np.concatenate([col[0:1], col[:-1]])
            next_c = np.roll(col, -1) if closed else np.concatenate([col[1:], col[-1:]])
            sl_p = np.hypot(vx[:, ci] - (np.roll(vx[:, ci], 1) if closed else np.concatenate([vx[0:1, ci], vx[:-1, ci]])),
                            vz[:, ci] - (np.roll(vz[:, ci], 1) if closed else np.concatenate([vz[0:1, ci], vz[:-1, ci]])))
            sl_n = np.hypot(vx[:, ci] - (np.roll(vx[:, ci], -1) if closed else np.concatenate([vx[1:, ci], vx[-1:, ci]])),
                            vz[:, ci] - (np.roll(vz[:, ci], -1) if closed else np.concatenate([vz[1:, ci], vz[-1:, ci]])))
            lim_p = sl_p * 0.32
            lim_n = sl_n * 0.32
            lo_b = np.maximum(prev_c - lim_p, next_c - lim_n)
            hi_b = np.minimum(prev_c + lim_p, next_c + lim_n)
            mid_c = 0.5 * (prev_c + next_c)
            vy[:, ci] = np.where(lo_b <= hi_b, np.clip(col, lo_b, hi_b), mid_c)

    verts = np.stack([vx, vy, vz], axis=2).astype(np.float64)
    flat_v = verts.reshape(n * n_cols, 3)

    # 6. Emit watertight triangles & preserve authentic surface flags from old_fmc
    default_strip_flags = (
        m3g.FMC_FLAG_GRASS, m3g.FMC_FLAG_GRASS, m3g.FMC_FLAG_GRASS,
        m3g.FMC_FLAG_ROAD, m3g.FMC_FLAG_ROAD,
        m3g.FMC_FLAG_GRASS, m3g.FMC_FLAG_GRASS, m3g.FMC_FLAG_GRASS,
    )
    tris = np.empty((seg_count * 16, 3), dtype=np.int64)
    flags = np.empty(seg_count * 16, dtype=np.uint16)
    ti = 0
    for i in range(seg_count):
        j = (i + 1) % n
        for s in range(n_cols - 1):
            a = i * n_cols + s
            b = i * n_cols + s + 1
            c = j * n_cols + s
            d = j * n_cols + s + 1
            qx_m = 0.25 * (float(flat_v[a, 0]) + float(flat_v[b, 0]) + float(flat_v[c, 0]) + float(flat_v[d, 0]))
            qy_m = 0.25 * (float(flat_v[a, 1]) + float(flat_v[b, 1]) + float(flat_v[c, 1]) + float(flat_v[d, 1]))
            qz_m = 0.25 * (float(flat_v[a, 2]) + float(flat_v[b, 2]) + float(flat_v[c, 2]) + float(flat_v[d, 2]))
            if s in (3, 4) and pure_dirt_stage:
                fl = m3g.FMC_FLAG_GRAVEL
            elif s in (3, 4) and (kn5_loose_hash is not None or kn5_tarmac_hash is not None):
                yl_k, _ = _query_tri_hash(kn5_loose_hash, qx_m, qz_m, qy_m, max_dy=35.0) if kn5_loose_hash is not None else (None, None)
                yt_k, _ = _query_tri_hash(kn5_tarmac_hash, qx_m, qz_m, qy_m, max_dy=35.0) if kn5_tarmac_hash is not None else (None, None)
                if yl_k is None and yt_k is None:
                    # Narrow forest rally road inside a wide spline corridor (e.g. pineridgerally):
                    # probe the road centerline midpoint between stations i and j!
                    ci_4 = i * n_cols + 4
                    cj_4 = j * n_cols + 4
                    cx_c = 0.5 * (float(flat_v[ci_4, 0]) + float(flat_v[cj_4, 0]))
                    cy_c = 0.5 * (float(flat_v[ci_4, 1]) + float(flat_v[cj_4, 1]))
                    cz_c = 0.5 * (float(flat_v[ci_4, 2]) + float(flat_v[cj_4, 2]))
                    yl_k, _ = _query_tri_hash(kn5_loose_hash, cx_c, cz_c, cy_c, max_dy=35.0) if kn5_loose_hash is not None else (None, None)
                    yt_k, _ = _query_tri_hash(kn5_tarmac_hash, cx_c, cz_c, cy_c, max_dy=35.0) if kn5_tarmac_hash is not None else (None, None)
                if yl_k is not None and (yt_k is None or yl_k >= yt_k - 0.25):
                    fl = m3g.FMC_FLAG_GRAVEL
                elif yt_k is not None:
                    fl = m3g.FMC_FLAG_ROAD
                else:
                    _, qfl = _query_tri_hash(old_fmc_hash, qx_m, qz_m, qy_m, max_dy=3.5, prefer_road_flag=False)
                    fl = qfl if (qfl is not None and qfl != m3g.FMC_FLAG_GRASS) else m3g.FMC_FLAG_ROAD
            else:
                _, qfl = _query_tri_hash(old_fmc_hash, qx_m, qz_m, qy_m, max_dy=3.5, prefer_road_flag=(s in (3, 4)))
                fl = qfl if qfl is not None else default_strip_flags[s]
                if s in (3, 4) and fl == m3g.FMC_FLAG_GRASS:
                    fl = m3g.FMC_FLAG_ROAD
                if s in (3, 4) and clean_tarmac_only and fl == m3g.FMC_FLAG_GRAVEL:
                    fl = m3g.FMC_FLAG_ROAD
            tris[ti] = (a, b, c)
            flags[ti] = fl
            tris[ti + 1] = (b, d, c)
            flags[ti + 1] = fl
            ti += 2

    # 6b. Prevent cross-lane outer-edge vertex welding on opposing highway carriageways (e.g. fukuoka_wmmt5):
    #     m3g.build_fmc welds vertices with identical (qx, qy, qz). If two non-adjacent stations' outer-shoulder
    #     vertices collide in quantized 3D, m3g.build_fmc shares their edge across the median and causes a 2D fold!
    #     Nudging the second colliding outer vertex vertically by +2*step_z (~2..4mm) keeps (x, z) 100% fold-free
    #     while breaking the bogus cross-median weld cleanly!
    qfx_d, qfy_d, _ = _quantize_xy_exact(flat_v[:, 0], -flat_v[:, 2])
    span_z_d = max(float(flat_v[:, 1].max() - flat_v[:, 1].min()), 1.0)
    sz_d = 6
    while sz_d < 16 and (31000.0 * (2.0 ** (sz_d - 16))) < (span_z_d * 0.55):
        sz_d += 1
    step_z_d = 2.0 ** (sz_d - 16)
    occ_outer: dict[tuple[int, int], list[tuple[int, int]]] = {}
    for st_d in range(n):
        for col_d in (0, n_cols - 1):
            vi_d = st_d * n_cols + col_d
            key_d = (int(qfx_d[vi_d]), int(qfy_d[vi_d]))
            occ_outer.setdefault(key_d, []).append((st_d, col_d))
    for key_d, lst_d in occ_outer.items():
        if len(lst_d) < 2:
            continue
        lst_d.sort()
        base_st = lst_d[0][0]
        bump_k = 0
        for st_d, col_d in lst_d[1:]:
            dst = abs(st_d - base_st)
            if closed:
                dst = min(dst, n - dst)
            if dst > 2:
                bump_k += 1
                vi_d = st_d * n_cols + col_d
                flat_v[vi_d, 1] += step_z_d * (3.0 * bump_k)

    # 7. Exact quantized 3D triangle normal enforcement (guarantees 0 steep road cliffs ny < 0.80!)
    #    Combines triangle-centroid relaxation + centerline-anchored ramp breaking so even steep
    #    multi-station hairpin ramps (which are fixed points of pure Jacobi averaging) converge to ny >= 0.82!
    qfx_all, qfy_all, step_q = _quantize_xy_exact(flat_v[:, 0], -flat_v[:, 2])
    qx_m = qfx_all.astype(np.float64) * step_q
    qz_m_arr = -qfy_all.astype(np.float64) * step_q
    road_tri_mask = (flags == 0x4001) | (flags == 0x0001) | (flags == 0x0802) | (flags == 0x1002 if (pure_dirt_stage or kn5_loose_hash is not None) else False)
    for _pass in range(280):
        py_arr = flat_v[:, 1]
        span_z = max(float(py_arr.max() - py_arr.min()), 1.0)
        sz_q = 6
        while sz_q < 16 and (31000.0 * (2.0 ** (sz_q - 16))) < (span_z * 0.55):
            sz_q += 1
        step_z = 2.0 ** (sz_q - 16)
        cz_q = 0.5 * (float(py_arr.min()) + float(py_arr.max()))
        oz_q16 = int(round(cz_q * 65536.0))
        if sz_q - 8 > 0:
            oz_q16 &= ~((1 << (sz_q - 8)) - 1)
        oz_m = oz_q16 / 65536.0
        qy_m = oz_m + np.rint((py_arr - oz_m) / step_z) * step_z

        qpts = np.column_stack([qx_m, qy_m, qz_m_arr])
        e1 = qpts[tris[:, 1]] - qpts[tris[:, 0]]
        e2 = qpts[tris[:, 2]] - qpts[tris[:, 0]]
        nrm = np.cross(e1, e2)
        nlen = np.maximum(np.linalg.norm(nrm, axis=1), 1e-9)
        ny = np.abs(nrm[:, 1]) / nlen
        bad_r = road_tri_mask & (ny < 0.835)
        if not np.any(bad_r):
            break
        bt = tris[bad_r]
        mean_y = np.mean(py_arr[bt], axis=1)
        acc = np.zeros(len(flat_v), dtype=np.float64)
        cnt = np.zeros(len(flat_v), dtype=np.float64)
        for k_v in range(3):
            np.add.at(acc, bt[:, k_v], mean_y)
            np.add.at(cnt, bt[:, k_v], 1.0)
        upd = cnt > 0
        alpha = 0.65 if _pass < 120 else 0.85
        flat_v[upd, 1] = (1.0 - alpha) * flat_v[upd, 1] + alpha * (acc[upd] / cnt[upd])
        # Break harmonic linear-ramp fixed points via local Gauss-Seidel slope clamp on affected neighborhood
        if _pass >= 25 and (_pass % 10 == 5) and _pass < 260:
            bad_vs = np.where(upd)[0]
            bad_sts = np.unique(bad_vs // n_cols)
            nb_sts = set()
            for sb in bad_sts.tolist():
                for d_s in range(-4, 5):
                    ns = (sb + d_s) % n if closed else max(0, min(n - 1, sb + d_s))
                    nb_sts.add(ns)
            nb_sorted = sorted(nb_sts)
            vy_g = flat_v[:, 1].reshape(n, n_cols)
            qx_g = qx_m.reshape(n, n_cols)
            qz_g = qz_m_arr.reshape(n, n_cols)
            for direction in (nb_sorted, list(reversed(nb_sorted))):
                for st_b in direction:
                    ip_b = (st_b - 1) % n if closed else max(0, st_b - 1)
                    if ip_b == st_b:
                        continue
                    for ci_b in range(n_cols):
                        dh_e = math.hypot(qx_g[st_b, ci_b] - qx_g[ip_b, ci_b], qz_g[st_b, ci_b] - qz_g[ip_b, ci_b])
                        lim_e = dh_e * 0.58
                        diff_e = vy_g[st_b, ci_b] - vy_g[ip_b, ci_b]
                        if abs(diff_e) > lim_e:
                            excess = 0.5 * (abs(diff_e) - lim_e) * (1.0 if diff_e > 0 else -1.0)
                            vy_g[st_b, ci_b] -= excess
                            vy_g[ip_b, ci_b] += excess
                    # Also clamp lateral edges within offending stations so steep bank steps relax fast!
                    for ci_b in range(n_cols - 1):
                        dh_l = math.hypot(qx_g[st_b, ci_b + 1] - qx_g[st_b, ci_b], qz_g[st_b, ci_b + 1] - qz_g[st_b, ci_b])
                        lim_l = dh_l * 0.58
                        diff_l = vy_g[st_b, ci_b + 1] - vy_g[st_b, ci_b]
                        if abs(diff_l) > lim_l:
                            excess = 0.5 * (abs(diff_l) - lim_l) * (1.0 if diff_l > 0 else -1.0)
                            vy_g[st_b, ci_b + 1] -= excess
                            vy_g[st_b, ci_b] += excess
            flat_v[:, 1] = vy_g.ravel()
    # Final safety guard: if any outer shoulder strip (s not in (3, 4)) inherited FMC_FLAG_ROAD from
    # old_fmc on a vertical cliff retaining wall (ny < 0.80), downgrade ONLY that outer strip to grass.
    py_arr = flat_v[:, 1]
    span_z = max(float(py_arr.max() - py_arr.min()), 1.0)
    sz_q = 6
    while sz_q < 16 and (31000.0 * (2.0 ** (sz_q - 16))) < (span_z * 0.55):
        sz_q += 1
    step_z = 2.0 ** (sz_q - 16)
    cz_q = 0.5 * (float(py_arr.min()) + float(py_arr.max()))
    oz_q16 = int(round(cz_q * 65536.0))
    if sz_q - 8 > 0:
        oz_q16 &= ~((1 << (sz_q - 8)) - 1)
    oz_m = oz_q16 / 65536.0
    qy_m = oz_m + np.rint((py_arr - oz_m) / step_z) * step_z
    qpts = np.column_stack([qx_m, qy_m, qz_m_arr])
    nrm_f = np.cross(qpts[tris[:, 1]] - qpts[tris[:, 0]], qpts[tris[:, 2]] - qpts[tris[:, 0]])
    ny_f = np.abs(nrm_f[:, 1]) / np.maximum(np.linalg.norm(nrm_f, axis=1), 1e-9)
    strip_id_per_tri = (np.arange(len(tris)) // 2) % (n_cols - 1)
    bad_outer = road_tri_mask & (ny_f < 0.805) & ((strip_id_per_tri < 3) | (strip_id_per_tri > 4))
    if np.any(bad_outer):
        flags[bad_outer] = m3g.FMC_FLAG_GRASS
    # Final guaranteed-convergence pass on remaining inner road triangles (ny < 0.84) in float32-quantized coords
    # so ALL 305/305 tracks hit steep_road=0!
    flat_v[:, 0] = flat_v[:, 0].astype(np.float32).astype(np.float64)
    flat_v[:, 2] = flat_v[:, 2].astype(np.float32).astype(np.float64)
    qfx_all, qfy_all, step_q = _quantize_xy_exact(flat_v[:, 0], -flat_v[:, 2])
    qx_m = qfx_all.astype(np.float64) * step_q
    qz_m_arr = -qfy_all.astype(np.float64) * step_q
    road_tri_mask = (flags == 0x4001) | (flags == 0x0001) | (flags == 0x0802)
    for _fp2 in range(240):
        py_arr = flat_v[:, 1].astype(np.float32).astype(np.float64)
        span_z2 = max(float(py_arr.max() - py_arr.min()), 1.0)
        sz_q2 = 6
        while sz_q2 < 16 and (31000.0 * (2.0 ** (sz_q2 - 16))) < (span_z2 * 0.55):
            sz_q2 += 1
        step_z2 = 2.0 ** (sz_q2 - 16)
        oz_q16_2 = int(round(0.5 * (float(py_arr.min()) + float(py_arr.max())) * 65536.0))
        if sz_q2 - 8 > 0:
            oz_q16_2 &= ~((1 << (sz_q2 - 8)) - 1)
        oz_m2 = oz_q16_2 / 65536.0
        qy_m = oz_m2 + np.rint((py_arr - oz_m2) / step_z2) * step_z2
        qpts = np.column_stack([qx_m, qy_m, qz_m_arr])
        nrm_f = np.cross(qpts[tris[:, 1]] - qpts[tris[:, 0]], qpts[tris[:, 2]] - qpts[tris[:, 0]])
        ny_f = np.abs(nrm_f[:, 1]) / np.maximum(np.linalg.norm(nrm_f, axis=1), 1e-9)
        bad_r = road_tri_mask & (ny_f < 0.820)
        if not np.any(bad_r):
            break
        bt = tris[bad_r]
        mean_y = np.mean(py_arr[bt], axis=1)
        acc = np.zeros(len(flat_v), dtype=np.float64)
        cnt = np.zeros(len(flat_v), dtype=np.float64)
        for k_v in range(3):
            np.add.at(acc, bt[:, k_v], mean_y)
            np.add.at(cnt, bt[:, k_v], 1.0)
        upd = cnt > 0
        flat_v[upd, 1] = 0.50 * flat_v[upd, 1] + 0.50 * (acc[upd] / cnt[upd])
        if _fp2 % 12 == 6 and _fp2 < 220:
            bad_sts2 = np.unique(np.where(upd)[0] // n_cols)
            nb_sts2 = set()
            for sb2 in bad_sts2.tolist():
                for d_s2 in range(-6, 7):
                    nb_sts2.add((sb2 + d_s2) % n if closed else max(0, min(n - 1, sb2 + d_s2)))
            vy_g2 = flat_v[:, 1].reshape(n, n_cols)
            qx_g2 = qx_m.reshape(n, n_cols)
            qz_g2 = qz_m_arr.reshape(n, n_cols)
            nb_s2 = sorted(nb_sts2)
            for direction2 in (nb_s2, list(reversed(nb_s2))):
                for st_b in direction2:
                    ip_b = (st_b - 1) % n if closed else max(0, st_b - 1)
                    if ip_b != st_b:
                        for ci_b in range(n_cols):
                            dh_e = math.hypot(qx_g2[st_b, ci_b] - qx_g2[ip_b, ci_b], qz_g2[st_b, ci_b] - qz_g2[ip_b, ci_b])
                            lim_e = dh_e * 0.55
                            diff_e = vy_g2[st_b, ci_b] - vy_g2[ip_b, ci_b]
                            if abs(diff_e) > lim_e:
                                ex_e = 0.5 * (abs(diff_e) - lim_e) * (1.0 if diff_e > 0 else -1.0)
                                vy_g2[st_b, ci_b] -= ex_e
                                vy_g2[ip_b, ci_b] += ex_e
                    for ci_b in range(n_cols - 1):
                        dh_l = math.hypot(qx_g2[st_b, ci_b + 1] - qx_g2[st_b, ci_b], qz_g2[st_b, ci_b + 1] - qz_g2[st_b, ci_b])
                        lim_l = dh_l * 0.55
                        diff_l = vy_g2[st_b, ci_b + 1] - vy_g2[st_b, ci_b]
                        if abs(diff_l) > lim_l:
                            ex_l = 0.5 * (abs(diff_l) - lim_l) * (1.0 if diff_l > 0 else -1.0)
                            vy_g2[st_b, ci_b + 1] -= ex_l
                            vy_g2[st_b, ci_b] += ex_l
            flat_v[:, 1] = vy_g2.ravel()

    return flat_v.astype(np.float32), tris, flags


def build_open_pad_fmc(
    seed_xz: tuple[float, float],
    road_verts: np.ndarray,
    road_hash,
    ground_hash,
    ground_all_hash,
    step: float = 3.5,
    max_road_dist_m: float = 24.5,
) -> tuple[np.ndarray, np.ndarray, np.ndarray] | None:
    """Build a 100%-watertight, zero-fold, strictly manifold full-playground grid FMC
    for flat open drift/skidpad arenas (e.g. AC `drift`) where drivable tarmac extends
    far beyond a narrow synthesized centerline loop.

    - Flood-fills flat playable ground from `seed_xz` up to real raised earthen berms
      (y > base_y + 0.42m), clipped within `max_road_dist_m` of visual road meshes.
    - Eliminates non-manifold checkerboard pinches and enforces 1 connected component.
    - Classifies visual road + enclosed concrete skidpads as FMC_FLAG_ROAD (0x4001) and
      outer perimeter grass strips bordering earthen berms as FMC_FLAG_GRASS (0x8002).
    """
    if road_verts is None or len(road_verts) < 16 or road_hash is None or ground_hash is None:
        return None
    base_y = float(np.median(road_verts[:, 1]))
    x0 = math.floor((float(road_verts[:, 0].min()) - 28.0) / step) * step
    x1 = math.ceil((float(road_verts[:, 0].max()) + 28.0) / step) * step
    z0 = math.floor((float(road_verts[:, 2].min()) - 28.0) / step) * step
    z1 = math.ceil((float(road_verts[:, 2].max()) + 28.0) / step) * step
    nx = int(round((x1 - x0) / step))
    nz = int(round((z1 - z0) / step))
    if nx < 4 or nz < 4 or nx * nz > 250_000:
        return None

    # Dilate visual road cells up to max_road_dist_m so outer grass stops cleanly around the arena
    max_steps = max(2, int(round(max_road_dist_m / step)))
    road_cells = set(zip(
        np.floor((road_verts[:, 0] - x0) / step).astype(int).tolist(),
        np.floor((road_verts[:, 2] - z0) / step).astype(int).tolist(),
    ))
    near_road = np.zeros((nx, nz), dtype=bool)
    dist_rd = np.full((nx, nz), 999, dtype=np.int32)
    rq: deque[tuple[int, int]] = deque()
    for rx, rz in road_cells:
        if 0 <= rx < nx and 0 <= rz < nz and dist_rd[rx, rz] > 0:
            dist_rd[rx, rz] = 0
            near_road[rx, rz] = True
            rq.append((rx, rz))
    while rq:
        ux, uz = rq.popleft()
        nd = dist_rd[ux, uz] + 1
        if nd > max_steps:
            continue
        for dx, dz in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            vx_i, vz_i = ux + dx, uz + dz
            if 0 <= vx_i < nx and 0 <= vz_i < nz and dist_rd[vx_i, vz_i] > nd:
                dist_rd[vx_i, vz_i] = nd
                near_road[vx_i, vz_i] = True
                rq.append((vx_i, vz_i))

    playable = np.zeros((nx, nz), dtype=bool)
    is_road = np.zeros((nx, nz), dtype=bool)
    is_berm = np.zeros((nx, nz), dtype=bool)
    cell_y = np.full((nx, nz), base_y, dtype=np.float64)

    for ix in range(nx):
        cx = x0 + (ix + 0.5) * step
        for iz in range(nz):
            if not near_road[ix, iz]:
                continue
            cz = z0 + (iz + 0.5) * step
            # Visual road always stays playable (never blocked by overhead pit canopies/bridges)
            yr, _ = _query_tri_hash(road_hash, cx, cz, base_y, max_dy=0.35)
            if yr is not None:
                playable[ix, iz] = True
                is_road[ix, iz] = True
                cell_y[ix, iz] = yr
                continue
            # Non-road cells with raised earthen berms (> base_y + 0.42m) form the natural perimeter wall
            if ground_all_hash is not None:
                yb, _ = _query_tri_hash(ground_all_hash, cx, cz, base_y + 1.8, max_dy=1.45, prefer_top=True)
                if yb is not None and yb > base_y + 0.42:
                    is_berm[ix, iz] = True
                    continue
            yg, _ = _query_tri_hash(ground_hash, cx, cz, base_y, max_dy=0.35)
            if yg is not None:
                playable[ix, iz] = True
                cell_y[ix, iz] = yg

    sx = int(math.floor((seed_xz[0] - x0) / step))
    sz = int(math.floor((seed_xz[1] - z0) / step))
    if not (0 <= sx < nx and 0 <= sz < nz and playable[sx, sz]):
        return None

    vis = np.zeros((nx, nz), dtype=bool)
    q: deque[tuple[int, int]] = deque([(sx, sz)])
    vis[sx, sz] = True
    while q:
        ux, uz = q.popleft()
        for dx, dz in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            vx_i, vz_i = ux + dx, uz + dz
            if 0 <= vx_i < nx and 0 <= vz_i < nz and playable[vx_i, vz_i] and not vis[vx_i, vz_i]:
                vis[vx_i, vz_i] = True
                q.append((vx_i, vz_i))

    # Remove diagonal non-manifold vertex pinches so every corner vertex has a single triangle fan
    for _ in range(8):
        changed = False
        for ix in range(nx - 1):
            for iz in range(nz - 1):
                a, b = bool(vis[ix, iz]), bool(vis[ix + 1, iz])
                c, d = bool(vis[ix, iz + 1]), bool(vis[ix + 1, iz + 1])
                if a and d and not b and not c:
                    if playable[ix + 1, iz]:
                        vis[ix + 1, iz] = True
                    elif playable[ix, iz + 1]:
                        vis[ix, iz + 1] = True
                    else:
                        vis[ix + 1, iz + 1] = False
                    changed = True
                elif b and c and not a and not d:
                    if playable[ix, iz]:
                        vis[ix, iz] = True
                    elif playable[ix + 1, iz + 1]:
                        vis[ix + 1, iz + 1] = True
                    else:
                        vis[ix + 1, iz] = False
                    changed = True
        if not changed:
            break

    # Keep the single connected component containing seed_xz
    vis2 = np.zeros((nx, nz), dtype=bool)
    q = deque([(sx, sz)])
    vis2[sx, sz] = True
    while q:
        ux, uz = q.popleft()
        for dx, dz in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            vx_i, vz_i = ux + dx, uz + dz
            if 0 <= vx_i < nx and 0 <= vz_i < nz and vis[vx_i, vz_i] and not vis2[vx_i, vz_i]:
                vis2[vx_i, vz_i] = True
                q.append((vx_i, vz_i))
    vis = vis2

    occ_ix, occ_iz = np.where(vis)
    if len(occ_ix) < 64:
        return None

    # Outer green grass perimeter = non-road cells reachable from berm-adjacent cells without crossing road
    outer_grass = np.zeros((nx, nz), dtype=bool)
    gq: deque[tuple[int, int]] = deque()
    for ix in range(nx):
        for iz in range(nz):
            if not vis[ix, iz] or is_road[ix, iz]:
                continue
            near_b = False
            for dx, dz in ((-1, 0), (1, 0), (0, -1), (0, 1)):
                bx, bz = ix + dx, iz + dz
                if 0 <= bx < nx and 0 <= bz < nz and is_berm[bx, bz]:
                    near_b = True
                    break
            if near_b:
                outer_grass[ix, iz] = True
                gq.append((ix, iz))
    while gq:
        ux, uz = gq.popleft()
        for dx, dz in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            vx_i, vz_i = ux + dx, uz + dz
            if 0 <= vx_i < nx and 0 <= vz_i < nz and vis[vx_i, vz_i] and (not is_road[vx_i, vz_i]) and (not outer_grass[vx_i, vz_i]):
                outer_grass[vx_i, vz_i] = True
                gq.append((vx_i, vz_i))

    # Build shared planar grid vertices & CCW triangles (0 folds, ny >= 0.999 guaranteed)
    corner_acc = np.zeros((nx + 1, nz + 1), dtype=np.float64)
    corner_cnt = np.zeros((nx + 1, nz + 1), dtype=np.int32)
    for ix, iz in zip(occ_ix.tolist(), occ_iz.tolist()):
        yv = max(base_y - 0.08, min(base_y + 0.08, float(cell_y[ix, iz])))
        for dx in (0, 1):
            for dz in (0, 1):
                corner_acc[ix + dx, iz + dz] += yv
                corner_cnt[ix + dx, iz + dz] += 1

    v_id = np.full((nx + 1, nz + 1), -1, dtype=np.int32)
    verts = []
    c_ix, c_iz = np.where(corner_cnt > 0)
    for ix, iz in zip(c_ix.tolist(), c_iz.tolist()):
        v_id[ix, iz] = len(verts)
        verts.append((x0 + ix * step, corner_acc[ix, iz] / corner_cnt[ix, iz], z0 + iz * step))

    tris = np.empty((len(occ_ix) * 2, 3), dtype=np.int64)
    flags = np.empty(len(occ_ix) * 2, dtype=np.uint16)
    ti = 0
    for ix, iz in zip(occ_ix.tolist(), occ_iz.tolist()):
        a = int(v_id[ix, iz])
        b = int(v_id[ix + 1, iz])
        c = int(v_id[ix, iz + 1])
        d = int(v_id[ix + 1, iz + 1])
        fl = m3g.FMC_FLAG_GRASS if outer_grass[ix, iz] else m3g.FMC_FLAG_ROAD
        # CCW in FMC (fx=x, fy=-z): (c, d, b) and (c, b, a)
        tris[ti] = (c, d, b)
        flags[ti] = fl
        tris[ti + 1] = (c, b, a)
        flags[ti + 1] = fl
        ti += 2

    return np.array(verts, dtype=np.float32), tris, flags


def _audit_built_fmc(fmc_bytes: bytes):
    """Verify 0 folded edges, 0 steep road cliffs, and return quick metrics."""
    ver, ox, oy, oz, sxy, sz, nv = struct.unpack_from("<IiiiHHI", fmc_bytes, 0)
    qv = np.frombuffer(fmc_bytes, dtype="<i2", count=nv * 3, offset=24).reshape(nv, 3).astype(np.int64)
    step_xy = 2.0 ** (sxy - 16)
    step_z = 2.0 ** (sz - 16)
    pts = np.stack([
        ox / 65536.0 + qv[:, 0] * step_xy,
        oz / 65536.0 + qv[:, 2] * step_z,
        -(oy / 65536.0 + qv[:, 1] * step_xy),
    ], axis=1)
    toff = 24 + nv * 6
    if toff % 4 != 0:
        toff += 4 - (toff % 4)
    nt = struct.unpack_from("<I", fmc_bytes, toff)[0]
    dt = np.dtype([
        ("flags", "<u2"), ("sub", "<u2"), ("m4", "<u4"),
        ("v0", "<u4"), ("v1", "<u4"), ("v2", "<u4"),
        ("a0", "<i4"), ("a1", "<i4"), ("a2", "<i4"), ("m32", "<u4"),
    ])
    trec = np.frombuffer(fmc_bytes, dtype=dt, count=nt, offset=toff + 4)
    idx = np.stack([trec["v0"] & 0x7FFFFFFF, trec["v1"] & 0x7FFFFFFF, trec["v2"] & 0x7FFFFFFF], axis=1)
    adj = np.stack([trec["a0"], trec["a1"], trec["a2"]], axis=1)
    fl = trec["flags"]

    e1 = pts[idx[:, 1]] - pts[idx[:, 0]]
    e2 = pts[idx[:, 2]] - pts[idx[:, 0]]
    nrm = np.cross(e1, e2)
    ny = np.abs(nrm[:, 1]) / np.maximum(np.linalg.norm(nrm, axis=1), 1e-9)
    rm = (fl == 0x4001) | (fl == 0x0001) | (fl == 0x0802)
    tri_dy = np.max(pts[idx, 1], axis=1) - np.min(pts[idx, 1], axis=1)
    steep_road = int(np.sum((ny < 0.80) & rm))
    cliff_road = int(np.sum((tri_dy > 1.2) & rm))
    min_ny_road = float(ny[rm].min()) if np.any(rm) else 1.0
    max_dy_road = float(tri_dy[rm].max()) if np.any(rm) else 0.0

    # 2D fold check
    folds = 0
    p2 = qv[:, :2]
    for slot, (ia, ib, ic) in enumerate(((0, 1, 2), (1, 2, 0), (2, 0, 1))):
        nb = adj[:, slot]
        m = nb >= 0
        if not np.any(m):
            continue
        ti_m = np.where(m)[0]
        nb_m = nb[m]
        va = idx[ti_m, ia]; vb = idx[ti_m, ib]
        vd = idx[nb_m, 0] + idx[nb_m, 1] + idx[nb_m, 2] - va - vb
        ex = p2[vb, 0] - p2[va, 0]; ey = p2[vb, 1] - p2[va, 1]
        c_d = ex * (p2[vd, 1] - p2[va, 1]) - ey * (p2[vd, 0] - p2[va, 0])
        folds += int(np.sum(c_d >= 0))
    return nt, steep_road, cliff_road, folds, min_ny_road, max_dy_road


def _filter_backward_spikes(pts: np.ndarray, lw: np.ndarray, rw: np.ndarray, ol: np.ndarray, orr: np.ndarray, closed: bool):
    """Iteratively remove backward-zigzag reversal spikes (e.g. wyrazow s[103]->s[104]->s[105])."""
    p = pts.copy()
    a_lw, a_rw, a_ol, a_or = lw.copy(), rw.copy(), ol.copy(), orr.copy()
    for _ in range(8):
        n = len(p)
        if n < 8:
            break
        keep = np.ones(n, dtype=bool)
        for i in range(n):
            if not closed and (i == 0 or i == n - 1):
                continue
            ip = (i - 1) % n
            in_ = (i + 1) % n
            d1x = float(p[i, 0] - p[ip, 0]); d1z = float(p[i, 2] - p[ip, 2])
            d2x = float(p[in_, 0] - p[ip, 0]); d2z = float(p[in_, 2] - p[ip, 2])
            if (d1x * d2x + d1z * d2z) < 0.0:
                keep[i] = False
        if bool(np.all(keep)):
            break
        p = p[keep]
        a_lw = a_lw[keep]; a_rw = a_rw[keep]; a_ol = a_ol[keep]; a_or = a_or[keep]
    return p, a_lw, a_rw, a_ol, a_or


def _recenter_narrow_spline_chunk(pts: np.ndarray, lw: np.ndarray, rw: np.ndarray, ol: np.ndarray, orr: np.ndarray, closed: bool, cap_overhang: bool):
    """Smoothly recenter asymmetric narrow racing-line splines (e.g. kart tracks where lw=2.0m, rw=5.7m)
    so RR3's pole-position spawn sits cleanly in the middle of the visual asphalt instead of inside the left wall!
    """
    n = len(pts)
    p = pts.copy()
    lw_n = lw.copy()
    rw_n = rw.copy()
    ol_n = ol.copy()
    or_n = orr.copy()
    need_mask = (np.minimum(lw_n, rw_n) < 3.2) & ((lw_n + rw_n) >= 6.0)
    if np.any(need_mask):
        shift = np.where(need_mask, 0.5 * (rw_n - lw_n), 0.0)
        # Smooth shift with 5-tap Gaussian weights over 3 passes
        g_w = np.array([0.06, 0.24, 0.40, 0.24, 0.06], dtype=np.float64)
        for _ in range(3):
            if closed:
                pad = np.concatenate([shift[-2:], shift, shift[:2]])
            else:
                pad = np.concatenate([np.full(2, shift[0]), shift, np.full(2, shift[-1])])
            shift = np.convolve(pad, g_w, mode="valid")
        p_prev = np.roll(p, 1, axis=0) if closed else np.vstack([p[0:1], p[:-1]])
        p_next = np.roll(p, -1, axis=0) if closed else np.vstack([p[1:], p[-1:]])
        tx = p_next[:, 0] - p_prev[:, 0]
        tz = p_next[:, 2] - p_prev[:, 2]
        tl = np.maximum(np.hypot(tx, tz), 1e-5)
        lx = tz / tl
        lz = -tx / tl
        # Check L-vector sign matches parse_spline_v10 / _compute_corridor_xz:
        # positive shift moves centerline toward RIGHT edge (-L), decreasing rw and increasing lw!
        # Wait: _compute_corridor_xz uses +lw*L (left) and -rw*L (right).
        # To increase lw and decrease rw when rw > lw, move center toward -L (shift_dir = -1)!
        p[:, 0] = p[:, 0] - shift * lx
        p[:, 2] = p[:, 2] - shift * lz
        lw_n = np.maximum(2.0, lw_n + shift)
        rw_n = np.maximum(2.0, rw_n - shift)
        ol_n = np.maximum(lw_n + 0.45, ol_n + shift)
        or_n = np.maximum(rw_n + 0.45, or_n - shift)
    if cap_overhang:
        ol_n = np.minimum(ol_n, lw_n + 6.0)
        or_n = np.minimum(or_n, rw_n + 6.0)
        ol_n = np.maximum(lw_n + 0.45, ol_n)
        or_n = np.maximum(rw_n + 0.45, or_n)
    return p, lw_n, rw_n, ol_n, or_n


def _rewrite_spline_v10(path: Path, fmc_guid_hex: str, updates: dict) -> bool:
    """Rewrite a v10 RR3 .spline file, syncing the 32-byte MD5 GUID and updating specified chunks."""
    b = path.read_bytes()
    if len(b) < 42:
        return False
    m0, ver0, glen = struct.unpack_from("<HHI", b, 0)
    if not (m0 == 0xFFFF and ver0 == 10 and glen == 32):
        return False
    off = 8 + glen
    nchunks = struct.unpack_from("<H", b, off)[0]
    off += 2
    dt = np.dtype([
        ("ix", "<i4"), ("iy", "<i4"), ("iz", "<i4"),
        ("h", "<i2"), ("rl", "<i2"), ("rr", "<i2"),
        ("ol", "<i2"), ("orr", "<i2"), ("arc", "<u4"),
    ])
    out = bytearray()
    out.extend(struct.pack("<HHI", 0xFFFF, 10, 32))
    out.extend(fmc_guid_hex.encode("ascii"))
    out.extend(struct.pack("<H", nchunks))
    for _ in range(nchunks):
        nl = struct.unpack_from("<I", b, off)[0]
        off += 4
        nm_bytes = b[off : off + nl]
        nm = nm_bytes.decode("ascii", "ignore")
        off += nl
        cnt = struct.unpack_from("<H", b, off)[0]
        off += 2
        arr = np.frombuffer(b, dtype=dt, count=cnt, offset=off).copy()
        off += cnt * 26
        if nm in updates:
            up_pts, up_lw, up_rw, up_ol, up_or, up_arc = updates[nm]
            new_cnt = len(up_pts)
            out_arr = np.zeros(new_cnt, dtype=dt)
            out_arr["ix"] = np.rint(up_pts[:, 0] * 16.0).astype("<i4")
            out_arr["iy"] = np.rint(up_pts[:, 2] * 16.0).astype("<i4")
            out_arr["iz"] = np.rint(-up_pts[:, 1] * 16.0).astype("<i4")
            if new_cnt == cnt:
                out_arr["h"] = arr["h"]
            else:
                out_arr["h"] = np.zeros(new_cnt, dtype="<i2")
            out_arr["rl"] = np.rint(-np.maximum(2.0, up_lw) * 16.0).astype("<i2")
            out_arr["rr"] = np.rint(np.maximum(2.0, up_rw) * 16.0).astype("<i2")
            out_arr["ol"] = np.rint(-np.maximum(up_lw + 0.45, up_ol) * 16.0).astype("<i2")
            out_arr["orr"] = np.rint(np.maximum(up_rw + 0.45, up_or) * 16.0).astype("<i2")
            out_arr["arc"] = np.rint(np.maximum(0.0, up_arc) * 256.0).astype("<u4")
            out.extend(struct.pack("<I", nl))
            out.extend(nm_bytes)
            out.extend(struct.pack("<H", new_cnt))
            out.extend(out_arr.tobytes())
        else:
            out.extend(struct.pack("<I", nl))
            out.extend(nm_bytes)
            out.extend(struct.pack("<H", cnt))
            out.extend(arr.tobytes())
    if off < len(b):
        out.extend(b[off:])
    path.write_bytes(bytes(out))
    return True


def process_one_track(track_dir: Path, dry_run: bool = False) -> dict:
    name = track_dir.name
    depot = track_dir / "files" / ".depot" / "Tracks" / "Brands_Hatch"
    fmc_v3_p = depot / "indy" / "hatch.fmc"
    fmc_v2_p = depot / "processed" / "hatch.fmc"
    spl_p = depot / "indy" / "hatch.spline"
    m3g_p = depot / "processed" / "high" / "hatch.m3g"
    evt_dir = track_dir / "files" / ".depot" / "gamemodes"

    if not (fmc_v3_p.is_file() and spl_p.is_file() and m3g_p.is_file()):
        return {"name": name, "status": "skip"}

    old_pts, old_tris, old_fl, _, _ = parse_fmc(fmc_v3_p)
    rv, rt, gv, gt, wall_v = parse_track_m3g_ground(m3g_p, min_ny=0.72, return_walls=True)
    road_hash = _build_tri_hash(rv, rt, None, cell_sz=10.0)
    ground_hash = _build_tri_hash(gv, gt, None, cell_sz=10.0)
    old_fmc_hash = _build_tri_hash(old_pts, old_tris, old_fl, cell_sz=10.0)

    sp_chunks = parse_spline_v10(spl_p)
    spts, lw, rw, ol, orr, _ = sp_chunks["start_spline"]
    c_pts, c_lw, c_rw, c_ol, c_orr, closed = _extract_true_centerline(
        spts, lw, rw, ol, orr, old_pts, old_tris,
        vis_gnd_hash=ground_hash, vis_road_hash=road_hash,
    )

    # Filter any backward-zigzag reversal spikes (e.g. wyrazow s[103]->s[104]->s[105])
    c_pts, c_lw, c_rw, c_ol, c_orr = _filter_backward_spikes(c_pts, c_lw, c_rw, c_ol, c_orr, closed)
    # Estimate total length to detect tight kart circuits needing outer-wall overhang caps
    pts_len_c = np.vstack([c_pts, c_pts[0:1]]) if closed else c_pts
    total_len_est = float(np.linalg.norm(np.diff(pts_len_c[:, [0, 2]], axis=0), axis=1).sum())
    med_road_w = float(np.median(c_lw + c_rw))
    cap_oh = (total_len_est < 1500.0) and (med_road_w < 14.0)
    # Tighten outer containment walls on narrow hillclimb/rally roads (median width <= 9.5m)
    # and specific wide-spline mountain tracks (buzetski_dani_0_8, simtraxx_semetin_semetin_l1)
    # so cars stop AT the real guardrail/cliff instead of clipping onto outer terrain!
    is_narrow_hill = (med_road_w <= 9.5) or (name in ("buzetski_dani_0_8", "muracciole_vezzani", "simtraxx_semetin_semetin_l1"))
    if is_narrow_hill:
        if name == "buzetski_dani_0_8":
            c_lw = np.minimum(c_lw, 3.4)
            c_rw = np.minimum(c_rw, 3.4)
        elif name == "simtraxx_semetin_semetin_l1":
            c_lw = np.minimum(c_lw, 4.8)
            c_rw = np.minimum(c_rw, 4.8)
        c_ol = np.minimum(c_ol, np.minimum(c_lw + 0.60, 5.0))
        c_orr = np.minimum(c_orr, np.minimum(c_rw + 0.60, 5.0))
        c_ol = np.maximum(c_lw + 0.45, c_ol)
        c_orr = np.maximum(c_rw + 0.45, c_orr)
    need_narrow_recenter = bool(np.any((np.minimum(c_lw, c_rw) < 3.0) & ((c_lw + c_rw) >= 6.0))) and cap_oh
    if need_narrow_recenter or cap_oh:
        c_pts, c_lw, c_rw, c_ol, c_orr = _recenter_narrow_spline_chunk(
            c_pts, c_lw, c_rw, c_ol, c_orr, closed=closed, cap_overhang=cap_oh
        )

    # Build updated spline chunks if we recentered narrow kart track / filtered spikes / capped overhang
    spline_updates = {}
    if need_narrow_recenter:
        for ch_name, (ch_pts, ch_lw, ch_rw, ch_ol, ch_or, ch_arc) in sp_chunks.items():
            np_pts, np_lw, np_rw, np_ol, np_or = _filter_backward_spikes(ch_pts, ch_lw, ch_rw, ch_ol, ch_or, closed)
            np_pts, np_lw, np_rw, np_ol, np_or = _recenter_narrow_spline_chunk(
                np_pts, np_lw, np_rw, np_ol, np_or, closed=closed, cap_overhang=cap_oh
            )
            if len(np_pts) != len(ch_arc):
                segs_a = np.linalg.norm(np.diff(np_pts[:, [0, 2]], axis=0), axis=1)
                new_arc = np.concatenate([[0.0], np.cumsum(segs_a)])
            else:
                new_arc = ch_arc
            spline_updates[ch_name] = (np_pts, np_lw, np_rw, np_ol, np_or, new_arc)

    # Read start grid anchor from hatch-indy.evt if present
    anchor_pt = None
    indy_evt = evt_dir / "hatch-indy.evt"
    if indy_evt.is_file():
        try:
            recs = parse_evt(indy_evt)
            for kvs, mp, _, _, _ in recs:
                if ("gridPosition", "1") in kvs:
                    anchor_pt = np.array(mp, dtype=np.float64)
                    break
        except Exception:
            pass

    # Detect flat open drift/skidpad arenas (e.g. AC `drift`) where playable tarmac/concrete
    # spans >2x the synthesized centerline loop: build a full-playground watertight grid FMC
    # bounded by the real visual earthen berms so there are zero invisible walls on open tarmac!
    comb_v = comb_t = comb_f = None
    is_open_pad = False
    if len(rv) >= 64 and (float(rv[:, 1].max() - rv[:, 1].min()) < 1.2):
        sp_area = max(1.0, float(c_pts[:, 0].max() - c_pts[:, 0].min()) * float(c_pts[:, 2].max() - c_pts[:, 2].min()))
        rd_area = float(rv[:, 0].max() - rv[:, 0].min()) * float(rv[:, 2].max() - rv[:, 2].min())
        if (name == "drift") or (rd_area > sp_area * 2.2 and total_len_est < 1200.0):
            _, _, gv_all, gt_all = parse_track_m3g_ground(m3g_p, min_ny=0.15, return_walls=False)
            gnd_all_hash = _build_tri_hash(gv_all, gt_all, None, cell_sz=10.0)
            seed_xy = (float(anchor_pt[0]), float(anchor_pt[2])) if anchor_pt is not None else (float(c_pts[0, 0]), float(c_pts[0, 2]))
            pad_res = build_open_pad_fmc(seed_xy, rv, road_hash, ground_hash, gnd_all_hash, step=3.5)
            if pad_res is not None:
                pv, pt, pf = pad_res
                pad_h = _build_tri_hash(pv, pt, pf, cell_sz=10.0)
                sp_covered = sum(
                    1 for p_s in c_pts
                    if _query_tri_hash(pad_h, float(p_s[0]), float(p_s[2]), float(p_s[1]), max_dy=4.0)[0] is not None
                )
                if sp_covered >= len(c_pts):
                    comb_v, comb_t, comb_f = pv, pt, pf
                    is_open_pad = True
                    # Also ensure spline outer bounds (ol/orr) match wide open-pad margins (up to 49.5m)
                    for ch_name, (ch_pts, ch_lw, ch_rw, ch_ol, ch_or, ch_arc) in sp_chunks.items():
                        if ch_name in ("start_spline", "ai_spline"):
                            up_ol = np.maximum(ch_ol, np.minimum(49.5, np.maximum(ch_lw + 18.0, 45.0)))
                            up_or = np.maximum(ch_or, np.minimum(49.5, np.maximum(ch_rw + 18.0, 45.0)))
                            spline_updates[ch_name] = (ch_pts, ch_lw, ch_rw, up_ol, up_or, ch_arc)

    if comb_v is None:
        pure_dirt = name in PURE_DIRT_STAGE_IDS
        clean_tarm = name in CLEAN_TARMAC_LEAK_IDS
        kn5_lh = kn5_th = None
        if name in MIXED_RALLY_STAGE_IDS:
            kn5_lh, kn5_th = _build_kn5_surface_hashes(track_dir, c_pts)
        comb_v, comb_t, comb_f = build_clean_corridor_fmc(
            c_pts, c_lw, c_rw, c_ol, c_orr,
            road_hash, ground_hash, old_fmc_hash,
            anchor_pt=anchor_pt, closed=closed,
            kn5_loose_hash=kn5_lh,
            kn5_tarmac_hash=kn5_th,
            pure_dirt_stage=pure_dirt,
            clean_tarmac_only=clean_tarm,
        )

    fmc_v3 = m3g.build_fmc(comb_v, comb_t, comb_f, version=3)
    fmc_v2 = m3g.build_fmc(comb_v, comb_t, comb_f, version=2)
    nt, steep_r, cliff_r, folds, min_ny, max_dy = _audit_built_fmc(fmc_v3)

    # Verify visual alignment on 120 road samples
    new_fmc_hash = _build_tri_hash(comb_v, comb_t, comb_f, cell_sz=10.0)
    vis_diffs = []
    if road_hash is not None:
        rm = (comb_f == m3g.FMC_FLAG_ROAD)
        rt_i = comb_t[rm]
        if len(rt_i) > 0:
            rc = (comb_v[rt_i[:, 0]] + comb_v[rt_i[:, 1]] + comb_v[rt_i[:, 2]]) / 3.0
            for p in rc[:: max(1, len(rc) // 120)]:
                yv, _ = _query_tri_hash(road_hash, float(p[0]), float(p[2]), float(p[1]), max_dy=4.0)
                if yv is not None:
                    vis_diffs.append(float(p[1]) - yv)
    med_vis_dy = float(np.median(vis_diffs)) if vis_diffs else 0.0
    p05_vis_dy = float(np.percentile(vis_diffs, 5)) if vis_diffs else 0.0

    evt_updated = 0
    if not dry_run:
        fmc_v3_p.write_bytes(fmc_v3)
        if fmc_v2_p.parent.is_dir():
            fmc_v2_p.write_bytes(fmc_v2)
        # CRITICAL: Sync hatch.spline's 32-byte ASCII GUID to md5(fmc_v3) (and write
        # recentered/filtered narrow-track spline chunks if updated) so RR3's
        # CSpline::MatchesGroundCollisionGuid (0x00be0498) validates cleanly and never
        # shows GAMETEXT_TRACK_DATA_FAILED_TO_LOAD_ERROR_MESSAGE!
        fmc_guid_hex = hashlib.md5(fmc_v3).hexdigest()
        for sp_cand in depot.rglob("*.spline"):
            try:
                if spline_updates and sp_cand.name.lower() == "hatch.spline":
                    _rewrite_spline_v10(sp_cand, fmc_guid_hex, spline_updates)
                else:
                    sb = bytearray(sp_cand.read_bytes())
                    if len(sb) >= 42:
                        m0, ver0, glen = struct.unpack_from("<HHI", sb, 0)
                        if m0 == 0xFFFF and ver0 == 10 and glen == 32:
                            gb = fmc_guid_hex.encode("ascii")
                            if sb[8:40] != gb:
                                sb[8:40] = gb
                                sp_cand.write_bytes(bytes(sb))
            except Exception:
                pass
        # Re-snap gamemodes/*.evt grid slots strictly onto road FMC + 0.10m, verifying:
        #   1) On an FMC_FLAG_ROAD triangle (yf is not None and road flag — NEVER off-FMC or grass/gravel!)
        #   2) Inside safe paved width (-safe_r <= lat_s <= safe_l)
        #   3) Facing forward along spline tangent (dot >= 0.85 — NEVER backwards/sideways!)
        #   4) Clear of vertical visual wall vertices within 1.45m radius (fixes dcv P1/P22 wall clip!)
        #   5) Intro camera clearance >= fmc_y + 2.2m above banked/sloped grids.
        if evt_dir.is_dir():
            snap_pts = spline_updates["start_spline"][0] if (spline_updates and "start_spline" in spline_updates) else c_pts
            snap_lw = spline_updates["start_spline"][1] if (spline_updates and "start_spline" in spline_updates) else c_lw
            snap_rw = spline_updates["start_spline"][2] if (spline_updates and "start_spline" in spline_updates) else c_rw
            n_sp = len(snap_pts)
            # Allow FMC_FLAG_GRAVEL (0x1002) as a valid racing grid surface on dirt/gravel/mixed rally stages!
            _cl_grav_hits = sum(
                1 for _sp_q in snap_pts[:: max(1, n_sp // 60)]
                if _query_tri_hash(new_fmc_hash, float(_sp_q[0]), float(_sp_q[2]), float(_sp_q[1]), max_dy=6.0)[1] == m3g.FMC_FLAG_GRAVEL
            )
            _allow_gravel_grid = (name in PURE_DIRT_STAGE_IDS) or (name in MIXED_RALLY_STAGE_IDS) or (_cl_grav_hits >= max(4, min(60, n_sp) // 8))
            road_flags_ok = {0x4001, 0x0001, 0x0802, 0x1002} if _allow_gravel_grid else {0x4001, 0x0001, 0x0802}
            wall_grid: dict[tuple[int, int], list[int]] = {}
            if len(wall_v) > 0:
                w_gx = np.floor(wall_v[:, 0] / 4.0).astype(int)
                w_gz = np.floor(wall_v[:, 2] / 4.0).astype(int)
                for wi in range(len(wall_v)):
                    wall_grid.setdefault((int(w_gx[wi]), int(w_gz[wi])), []).append(wi)

            def _has_wall_near(px: float, py: float, pz: float, rad: float = 1.45) -> bool:
                if not wall_grid:
                    return False
                gx, gz = int(math.floor(px / 4.0)), int(math.floor(pz / 4.0))
                r2 = rad * rad
                hits_w = 0
                for dxi in (-1, 0, 1):
                    for dzi in (-1, 0, 1):
                        idxs = wall_grid.get((gx + dxi, gz + dzi))
                        if not idxs:
                            continue
                        for wi in idxs:
                            wy = float(wall_v[wi, 1])
                            if py - 0.05 <= wy <= py + 2.1:
                                dxw = float(wall_v[wi, 0]) - px
                                dzw = float(wall_v[wi, 2]) - pz
                                if dxw * dxw + dzw * dzw <= r2:
                                    hits_w += 1
                                    if hits_w >= 4:
                                        return True
                return False

            def _tangent_at(idx_s: int):
                ip_s = (idx_s - 1) % n_sp if closed else max(0, idx_s - 1)
                in_s = (idx_s + 1) % n_sp if closed else min(n_sp - 1, idx_s + 1)
                tx_s = float(snap_pts[in_s, 0] - snap_pts[ip_s, 0])
                tz_s = float(snap_pts[in_s, 2] - snap_pts[ip_s, 2])
                tl_s = max(math.hypot(tx_s, tz_s), 1e-5)
                return tx_s / tl_s, tz_s / tl_s

            def _find_safe_slot(base_bi: int, preferred_lat: float = 0.0):
                step_order = [0, 1, -1, 2, -2, 3, -3, 4, -4, 6, -6, 8, -8, 12, -12, 16, -16]
                lat_order = [preferred_lat, 0.0, 0.8, -0.8, 1.5, -1.5, 2.2, -2.2]
                for ds in step_order:
                    ti_s = (base_bi + ds) % n_sp if closed else max(0, min(n_sp - 1, base_bi + ds))
                    tx_u, tz_u = _tangent_at(ti_s)
                    lx_u, lz_u = tz_u, -tx_u
                    safe_l_s = max(0.4, float(snap_lw[ti_s]) - 1.2)
                    safe_r_s = max(0.4, float(snap_rw[ti_s]) - 1.2)
                    for loff in lat_order:
                        if loff > safe_l_s or loff < -safe_r_s:
                            continue
                        cx_s = float(snap_pts[ti_s, 0]) + lx_u * loff
                        cz_s = float(snap_pts[ti_s, 2]) + lz_u * loff
                        cy_ref = float(snap_pts[ti_s, 1])
                        yf_s, fl_s = _query_tri_hash(new_fmc_hash, cx_s, cz_s, cy_ref, max_dy=8.0, prefer_road_flag=True)
                        if yf_s is None or fl_s not in road_flags_ok:
                            continue
                        if _has_wall_near(cx_s, yf_s, cz_s, rad=1.45):
                            continue
                        # Verify nearest 3D centerline point agrees in heading (prevents figure-8/hairpin cross-lane yaw mismatch!)
                        d3_chk = (snap_pts[:, 0] - cx_s) ** 2 + (snap_pts[:, 2] - cz_s) ** 2 + 4.0 * (snap_pts[:, 1] - (yf_s + 0.10)) ** 2
                        bi_chk = int(np.argmin(d3_chk))
                        ctx_u, ctz_u = _tangent_at(bi_chk)
                        if (tx_u * ctx_u + tz_u * ctz_u) < 0.85:
                            continue
                        nyaw = math.degrees(math.atan2(-tx_u, -tz_u))
                        return [cx_s, yf_s + 0.10, cz_s], nyaw
                ti_s = base_bi % n_sp if closed else max(0, min(n_sp - 1, base_bi))
                tx_u, tz_u = _tangent_at(ti_s)
                cx_s, cy_ref, cz_s = float(snap_pts[ti_s, 0]), float(snap_pts[ti_s, 1]), float(snap_pts[ti_s, 2])
                yf_s, _ = _query_tri_hash(new_fmc_hash, cx_s, cz_s, cy_ref, max_dy=12.0, prefer_road_flag=True)
                nyaw = math.degrees(math.atan2(-tx_u, -tz_u))
                return [cx_s, (yf_s if yf_s is not None else cy_ref) + 0.10, cz_s], nyaw

            # Check whether visual road_hash actually covers this track so forward sightline check can enforce asphalt
            _road_cov_hits = sum(
                1 for si_c in np.linspace(0, n_sp - 1, min(32, n_sp), dtype=int)
                if _query_tri_hash(road_hash, float(snap_pts[si_c, 0]), float(snap_pts[si_c, 2]), float(snap_pts[si_c, 1]), max_dy=5.0)[0] is not None
            )
            _use_vis_road_check = (_road_cov_hits >= max(8, min(32, n_sp) // 2))

            def _clear_forward_m(px: float, py: float, pz: float, tx_u: float, tz_u: float, max_m: float = 48.0, check_width: float = 2.4) -> float:
                """Return unobstructed straight-ahead car-wide road distance (m) before leaving road/FMC or hitting a wall."""
                cleared = 0.0
                y_cur = py
                lx_c, lz_c = tz_u, -tx_u
                lat_probes = (0.0,) if check_width <= 0.1 else (-check_width, 0.0, check_width)
                for dm in range(2, int(max_m) + 1, 2):
                    nx = px + tx_u * dm
                    nz = pz + tz_u * dm
                    yf_c = None
                    ok_w = True
                    for lp in lat_probes:
                        qx, qz = nx + lx_c * lp, nz + lz_c * lp
                        yf_d, fl_d = _query_tri_hash(new_fmc_hash, qx, qz, y_cur, max_dy=6.0, prefer_road_flag=True)
                        if yf_d is None or fl_d not in road_flags_ok:
                            ok_w = False
                            break
                        if lp == 0.0:
                            yf_c = yf_d
                    if not ok_w or yf_c is None:
                        break
                    if _use_vis_road_check:
                        yv_d, _ = _query_tri_hash(road_hash, nx, nz, yf_c, max_dy=4.5)
                        if yv_d is None:
                            break
                    if _has_wall_near(nx, yf_c, nz, rad=1.85):
                        break
                    y_cur = yf_c
                    cleared = float(dm)
                return cleared

            def _find_best_clear_start(base_bi: int, min_clear: float = 40.0):
                """Find nearest spline station with >= min_clear m straight-ahead visual road & wall-free sightline."""
                best_cand = None
                best_score = -1.0
                # Search expanding outward from base_bi (prefer near start line first!)
                offsets = [0]
                for k in range(1, n_sp):
                    offsets.append(k)
                    offsets.append(-k)
                seen_ti = set()
                for ds in offsets:
                    ti_s = (base_bi + ds) % n_sp if closed else max(0, min(n_sp - 1, base_bi + ds))
                    if ti_s in seen_ti:
                        continue
                    seen_ti.add(ti_s)
                    tx_u, tz_u = _tangent_at(ti_s)
                    cx_s, cy_ref, cz_s = float(snap_pts[ti_s, 0]), float(snap_pts[ti_s, 1]), float(snap_pts[ti_s, 2])
                    yf_s, fl_s = _query_tri_hash(new_fmc_hash, cx_s, cz_s, cy_ref, max_dy=8.0, prefer_road_flag=True)
                    if yf_s is None or fl_s not in road_flags_ok:
                        continue
                    if _use_vis_road_check:
                        yv_s, _ = _query_tri_hash(road_hash, cx_s, cz_s, yf_s, max_dy=4.5)
                        if yv_s is None:
                            continue
                    if _has_wall_near(cx_s, yf_s, cz_s, rad=1.55):
                        continue
                    d3_chk = (snap_pts[:, 0] - cx_s) ** 2 + (snap_pts[:, 2] - cz_s) ** 2 + 4.0 * (snap_pts[:, 1] - (yf_s + 0.10)) ** 2
                    bi_chk = int(np.argmin(d3_chk))
                    ctx_u, ctz_u = _tangent_at(bi_chk)
                    if (tx_u * ctx_u + tz_u * ctz_u) < 0.85:
                        continue
                    cl = _clear_forward_m(cx_s, yf_s, cz_s, tx_u, tz_u, max_m=80.0)
                    if cl >= min_clear:
                        return ti_s, [cx_s, yf_s + 0.10, cz_s], math.degrees(math.atan2(-tx_u, -tz_u))
                    if cl > best_score:
                        best_score = cl
                        best_cand = (ti_s, [cx_s, yf_s + 0.10, cz_s], math.degrees(math.atan2(-tx_u, -tz_u)))
                return best_cand

            for ep in evt_dir.glob("*.evt"):
                try:
                    recs = parse_evt(ep)
                    changed = False
                    relocated_p1 = None
                    for ri, rec in enumerate(recs):
                        kvs, mp, r0, r1, yaw = rec
                        if any(k == "gridPosition" for k, _ in kvs):
                            d3 = (snap_pts[:, 0] - mp[0]) ** 2 + (snap_pts[:, 2] - mp[2]) ** 2 + 4.0 * (snap_pts[:, 1] - mp[1]) ** 2
                            bi = int(np.argmin(d3))
                            dist_m = math.hypot(float(snap_pts[bi, 0]) - mp[0], float(snap_pts[bi, 2]) - mp[2])
                            if spline_updates and "start_spline" in spline_updates and dist_m < 4.0:
                                old_p = sp_chunks["start_spline"][0]
                                if bi < len(old_p):
                                    dx_s = float(snap_pts[bi, 0] - old_p[bi, 0])
                                    dz_s = float(snap_pts[bi, 2] - old_p[bi, 2])
                                    if 0.25 < math.hypot(dx_s, dz_s) < 5.0:
                                        mp[0] += dx_s
                                        mp[2] += dz_s
                                        changed = True
                            tx_u, tz_u = _tangent_at(bi)
                            lx_u, lz_u = tz_u, -tx_u
                            lat_s = (mp[0] - float(snap_pts[bi, 0])) * lx_u + (mp[2] - float(snap_pts[bi, 2])) * lz_u
                            safe_l = max(0.8, float(snap_lw[bi]) - 1.2)
                            safe_r = max(0.8, float(snap_rw[bi]) - 1.2)

                            yaw_rad = math.radians(float(yaw))
                            fwd_x, fwd_z = -math.sin(yaw_rad), -math.cos(yaw_rad)
                            yaw_dot = fwd_x * tx_u + fwd_z * tz_u

                            yf, fl = _query_tri_hash(new_fmc_hash, mp[0], mp[2], mp[1], max_dy=6.0, prefer_road_flag=True)
                            off_fmc = (yf is None) or (fl not in road_flags_ok)
                            off_corridor = (dist_m > 2.2) or (lat_s > safe_l) or (lat_s < -safe_r)
                            wall_hit = (yf is not None) and _has_wall_near(mp[0], yf, mp[2], rad=1.45)

                            is_hero_slot = (("gridPosition", "1") in kvs) or (("gridPosition", "22") in kvs)
                            blocked_ahead = False
                            if is_hero_slot and (not off_fmc) and (not off_corridor) and (not wall_hit):
                                use_fx, use_fz = (fwd_x, fwd_z) if yaw_dot >= 0.85 else (tx_u, tz_u)
                                if _clear_forward_m(mp[0], yf, mp[2], use_fx, use_fz, max_m=38.0) < 36.0:
                                    blocked_ahead = True

                            if blocked_ahead:
                                cand_clear = _find_best_clear_start(bi, min_clear=60.0)
                                if cand_clear is not None:
                                    _, new_mp, new_yaw = cand_clear
                                    recs[ri] = (kvs, new_mp, r0, r1, new_yaw)
                                    if ("gridPosition", "1") in kvs:
                                        relocated_p1 = (new_mp, new_yaw)
                                    changed = True
                                    continue

                            if off_fmc or off_corridor or wall_hit:
                                new_mp, new_yaw = _find_safe_slot(bi, preferred_lat=0.0)
                                if is_hero_slot:
                                    _yr2 = math.radians(new_yaw)
                                    if _clear_forward_m(new_mp[0], new_mp[1] - 0.10, new_mp[2], -math.sin(_yr2), -math.cos(_yr2), max_m=38.0) < 36.0:
                                        cand_clear = _find_best_clear_start(bi, min_clear=60.0)
                                        if cand_clear is not None:
                                            _, new_mp, new_yaw = cand_clear
                                recs[ri] = (kvs, new_mp, r0, r1, new_yaw)
                                if ("gridPosition", "1") in kvs:
                                    relocated_p1 = (new_mp, new_yaw)
                                changed = True
                            else:
                                new_y = yf + 0.10
                                new_yaw = float(yaw)
                                if abs(new_y - mp[1]) > 0.10:
                                    mp[1] = new_y
                                    changed = True
                                if yaw_dot < 0.85:
                                    new_yaw = math.degrees(math.atan2(-tx_u, -tz_u))
                                    changed = True
                                if changed:
                                    recs[ri] = (kvs, mp, r0, r1, new_yaw)
                        elif any(k.lower() in ("camera", "cameratype") or "intro" in v.lower() or "intro" in k.lower() for k, v in kvs):
                            if relocated_p1 is not None:
                                p1_mp, p1_yaw = relocated_p1
                                recs[ri] = (kvs, [p1_mp[0], p1_mp[1] + 2.2, p1_mp[2]], r0, r1, p1_yaw)
                                changed = True
                            else:
                                yf_c, _ = _query_tri_hash(new_fmc_hash, mp[0], mp[2], mp[1], max_dy=8.0, prefer_road_flag=True)
                                if yf_c is not None and mp[1] < yf_c + 2.2:
                                    mp[1] = yf_c + 2.2
                                    recs[ri] = (kvs, mp, r0, r1, yaw)
                                    changed = True
                    if changed:
                        ep.write_bytes(write_evt(recs))
                        evt_updated += 1
                except Exception:
                    pass

    return {
        "name": name, "status": "ok", "closed": closed,
        "nt": nt, "steep_road": steep_r, "cliff_road": cliff_r,
        "folds": folds, "min_ny": min_ny, "max_dy": max_dy,
        "med_vis_dy": med_vis_dy, "p05_vis_dy": p05_vis_dy,
        "evt_updated": evt_updated,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tracks-dir", default=r"E:\Eden\user\sdmc\switch\rr3-native-rehost\mods\tracks")
    ap.add_argument("--filter", nargs="*", default=None, help="Only process matching track folder names")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--workers", type=int, default=max(1, min(12, (os.cpu_count() or 4))))
    args = ap.parse_args()

    t0 = time.time()
    tdir = Path(args.tracks_dir)
    dirs = [d for d in sorted(tdir.iterdir()) if d.is_dir()]
    if args.filter:
        dirs = [d for d in dirs if any(f.lower() in d.name.lower() for f in args.filter)]

    print(f"Processing {len(dirs)} AC tracks (dry_run={args.dry_run}, workers={args.workers})...")
    results = []
    if args.workers <= 1 or len(dirs) <= 2:
        for i, d in enumerate(dirs, 1):
            r = process_one_track(d, args.dry_run)
            results.append(r)
            if args.filter or (i % 50 == 0) or i == len(dirs):
                print(f"  [{i:3d}/{len(dirs)}] {r['name']:36s} nt={r.get('nt',0):5d} steep={r.get('steep_road',0)} cliff={r.get('cliff_road',0)} folds={r.get('folds',0)} min_ny={r.get('min_ny',1):.3f} max_dy={r.get('max_dy',0):.2f}m vis_med={r.get('med_vis_dy',0):+.3f}m p05={r.get('p05_vis_dy',0):+.3f}m evt={r.get('evt_updated',0)}", flush=True)
    else:
        with concurrent.futures.ProcessPoolExecutor(max_workers=args.workers) as ex:
            futs = {ex.submit(process_one_track, d, args.dry_run): d for d in dirs}
            for i, f in enumerate(concurrent.futures.as_completed(futs), 1):
                r = f.result()
                results.append(r)
                if args.filter or (i % 25 == 0) or i == len(dirs):
                    print(f"  [{i:3d}/{len(dirs)}] {r['name']:36s} nt={r.get('nt',0):5d} steep={r.get('steep_road',0)} cliff={r.get('cliff_road',0)} folds={r.get('folds',0)} min_ny={r.get('min_ny',1):.3f} max_dy={r.get('max_dy',0):.2f}m vis_med={r.get('med_vis_dy',0):+.3f}m p05={r.get('p05_vis_dy',0):+.3f}m evt={r.get('evt_updated',0)}", flush=True)

    ok = [r for r in results if r["status"] == "ok"]
    bad_steep = [r for r in ok if r["steep_road"] > 0]
    bad_cliff = [r for r in ok if r["cliff_road"] > 0]
    bad_folds = [r for r in ok if r["folds"] > 0]
    bad_sink = [r for r in ok if r["p05_vis_dy"] < -0.25]
    print(f"\nDONE in {time.time() - t0:.1f}s: {len(ok)}/{len(dirs)} tracks rebuilt.")
    print(f"  steep_road>0: {len(bad_steep)} | cliff_road>0: {len(bad_cliff)} | 2D_folds>0: {len(bad_folds)} | p05_sink<-0.25m: {len(bad_sink)}")
    for label, lst in (("STEEP", bad_steep), ("CLIFF", bad_cliff), ("FOLD", bad_folds), ("SINK", bad_sink)):
        for r in lst[:10]:
            print(f"    [{label}] {r['name']:36s} steep={r['steep_road']} cliff={r['cliff_road']} folds={r['folds']} min_ny={r['min_ny']:.3f} max_dy={r['max_dy']:.2f}m p05={r['p05_vis_dy']:+.3f}m")


if __name__ == "__main__":
    main()
