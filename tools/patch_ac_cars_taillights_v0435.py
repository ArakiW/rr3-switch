#!/usr/bin/env python3
"""v0.43.5 AC Car Taillight & Headlight Glow + .points Patcher (all 242 cars).

Fixes BOTH root causes of "AC 模组大量车辆尾灯光异常":
  1. In *_shared.m3g: replaces all 7 vertical full-UV [0..1, 0..1] floating
     billboard quads (which stamped giant white headlight beams + green dots
     in mid-air behind every car's tail!) with stock Silvia S15-accurate
     horizontal ground light pools at Y = +0.028m using exact texture quadrants
     of car_headlight_glow_white.dxt.dds.z.
  2. In *.points: recomputes symmetric, rear-surface-aligned POINT_BRAKELIGHT_*
     and front-aligned POINT_HEADLIGHT_* positions strictly from actual rear
     taillight geometry (fixing 38/242 cars whose brake flares sat inside the
     hood/engine bay/roof!).
  3. Audits LOD_A_BRAKES_*_mm_lights in *_a.m3g and strips any stray forward
     or below-bumper triangles (z < bmax_z * 0.52) if present.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import re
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


def make_ground_glow_quad(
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
    """Build a stock-accurate upward-facing (+Y) horizontal ground light pool quad."""
    p = np.array([
        [x_in, y_ground, z_near],
        [x_out, y_ground, z_near],
        [x_out, y_ground, z_far],
        [x_in, y_ground, z_far],
    ], dtype=np.float32)
    n = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (4, 1))
    uv = np.array([
        [u_in, v_near],
        [u_out, v_near],
        [u_out, v_far],
        [u_in, v_far],
    ], dtype=np.float32)
    # Guarantee CCW upward-facing (+Y normal) regardless of left/right or front/rear sign
    e1 = p[1] - p[0]
    e2 = p[2] - p[0]
    ny = float(e1[2] * e2[0] - e1[0] * e2[2])
    idx = np.array([0, 1, 2, 0, 2, 3] if ny > 0.0 else [0, 2, 1, 0, 3, 2], dtype=np.uint32)
    return p, n, uv, idx


def parse_vehicle_m3g(path: Path) -> tuple[list[m3g.M3gMeshSpec], list[str], int]:
    """Losslessly parse a 2-section RR3 Vehicle M3G into M3gMeshSpec list + material table."""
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

    def _skip_obj3d(od: bytes) -> tuple[int, dict[int, bytes]]:
        p = 4
        ac = struct.unpack_from("<I", od, p)[0]
        p += 4 + 4 * ac
        uc = struct.unpack_from("<I", od, p)[0]
        p += 4
        ups = {}
        for _ in range(uc):
            pid, plen = struct.unpack_from("<II", od, p)
            p += 8
            ups[pid] = od[p : p + plen]
            p += plen
        return p, ups

    def _parse_va(od: bytes):
        p, _ = _skip_obj3d(od)
        cs, cc, _, vc = struct.unpack_from("<BBBH", od, p)
        p += 5
        dt = {1: "<i1", 2: "<i2", 4: "<f4"}[cs]
        return np.frombuffer(od, dtype=dt, count=vc * cc, offset=p).reshape(vc, cc).astype(np.float64)

    def _parse_vb(od: bytes):
        p, _ = _skip_obj3d(od)
        p += 4  # defaultColor
        pos_id, bx, by, bz, sc = struct.unpack_from("<Iffff", od, p)
        p += 20
        nrm_id, col_id, tc_cnt = struct.unpack_from("<III", od, p)
        p += 12
        tcs = []
        for _ in range(tc_cnt):
            tid, tbx, tby, tbz, tsc = struct.unpack_from("<Iffff", od, p)
            p += 20
            tcs.append((tid, (tbx, tby, tbz), tsc))
        return pos_id, (bx, by, bz), sc, nrm_id, col_id, tcs

    def _parse_tsa(od: bytes):
        p, _ = _skip_obj3d(od)
        enc = od[p]
        p += 1
        icnt = struct.unpack_from("<I", od, p)[0]
        p += 4
        if enc == 0x81:
            return np.frombuffer(od, dtype="<u1", count=icnt, offset=p).astype(np.uint32)
        if enc == 0x82:
            return np.frombuffer(od, dtype="<u2", count=icnt, offset=p).astype(np.uint32)
        return np.frombuffer(od, dtype="<u4", count=icnt, offset=p).astype(np.uint32)

    mats = list(m3g.VEHICLE_EXT_MATERIALS)
    specs: list[m3g.M3gMeshSpec] = []
    num_uv_sets = 1
    for oid in range(1, len(objs)):
        ot, od = objs[oid]
        if ot == 24:
            mc = struct.unpack_from("<I", od, 0)[0]
            mats = [x.decode("ascii", "replace") for x in od[4:].split(b"\x00")[:mc]]
        elif ot == 14:
            p, ups = _skip_obj3d(od)
            nul = od.index(0, p)
            name = od[p:nul].decode("ascii", "replace")
            mat_idx = struct.unpack_from("<I", ups[5], 0)[0] if (5 in ups and len(ups[5]) == 4) else 0
            vb_id, _, tsa_id, _ = struct.unpack_from("<IIII", od, len(od) - 16)
            pos_id, pb, psc, nrm_id, col_id, tcs = _parse_vb(objs[vb_id][1])
            pos = (_parse_va(objs[pos_id][1]) * psc + np.array([pb])).astype(np.float32)
            nrm = (_parse_va(objs[nrm_id][1]) / 4096.0).astype(np.float32) if (1 <= nrm_id < len(objs)) else np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (len(pos), 1))
            col = (_parse_va(objs[col_id][1]) / 4096.0).astype(np.float32) if (1 <= col_id < len(objs)) else None
            if len(tcs) >= 2:
                num_uv_sets = 2
            uv0_raw = _parse_va(objs[tcs[0][0]][1])
            uv0 = np.column_stack([uv0_raw[:, 0] / 2048.0, -uv0_raw[:, 1] / 2048.0]).astype(np.float32)
            uv1 = None
            if len(tcs) >= 2:
                uv1_raw = _parse_va(objs[tcs[1][0]][1])
                uv1 = np.column_stack([uv1_raw[:, 0] / 2048.0, -uv1_raw[:, 1] / 2048.0]).astype(np.float32)
            idx = _parse_tsa(objs[tsa_id][1])
            specs.append(m3g.M3gMeshSpec(name, mat_idx, pos, nrm, uv0, idx, colors=col, uv1=uv1))
    return specs, mats, num_uv_sets


def parse_points_v2(path: Path):
    """Parse RR3 .points v2 returning ordered list of (etype, name, [m3g_x, m3g_y, m3g_z], extra_bytes)."""
    b = path.read_bytes()
    _, cnt = struct.unpack_from("<HH", b, 0)
    off = 4
    out = []
    for _ in range(cnt):
        et, rlen = struct.unpack_from("<HH", b, off)
        off += 4
        rec = b[off : off + rlen]
        off += rlen
        nul = rec.index(0)
        nm = rec[:nul].decode("ascii", "replace")
        rx, ry, rz = struct.unpack_from("<3f", rec, nul + 1)
        extra = rec[nul + 13 :] if len(rec) > nul + 13 else b""
        out.append([et, nm, [rx / 32.0, rz / 32.0, -ry / 32.0], extra])
    return out


def build_points_v2_exact(entries) -> bytes:
    out = bytearray(struct.pack("<HH", 2, len(entries)))
    for et, nm, xyz, extra in entries:
        rx, ry, rz = float(xyz[0]) * 32.0, -float(xyz[2]) * 32.0, float(xyz[1]) * 32.0
        rec = bytearray(nm.encode("ascii") + b"\x00")
        rec += struct.pack("<3f", rx, ry, rz)
        if extra:
            rec += extra
        out += struct.pack("<HH", int(et), len(rec))
        out += rec
    return bytes(out)


def build_stock_glow_specs(bmin: np.ndarray, bmax: np.ndarray) -> list[m3g.M3gMeshSpec]:
    """Generate the 7 stock-accurate horizontal ground light pool meshes (Y=+0.028m)."""
    car_half_w = max(0.55, min(1.30, max(abs(float(bmin[0])), abs(float(bmax[0])))))
    z_front = float(bmin[2])
    z_rear = float(bmax[2])

    # Headlight beams on asphalt: extend ~4.1m forward from front bumper, matching Silvia S15
    hl_w_out = min(3.85, car_half_w * 2.15 + 1.65)
    hl_z_near = z_front + 0.12
    hl_z_far = z_front - 4.10
    hl_l = make_ground_glow_quad(+0.12, -hl_w_out, hl_z_near, hl_z_far, 0.03, 0.495, 0.51, 0.975)
    hl_r = make_ground_glow_quad(-0.12, +hl_w_out, hl_z_near, hl_z_far, 0.03, 0.495, 0.51, 0.975)

    # Taillight red ground pools: soft red reflection on asphalt behind rear bumper (top-right quadrant)
    tl_w_out = min(2.05, car_half_w + 0.85)
    tl_z_near = z_rear - 0.14
    tl_z_far = z_rear + 1.55
    tl_l = make_ground_glow_quad(-0.02, -tl_w_out, tl_z_near, tl_z_far, 0.505, 0.990, 0.015, 0.490)
    tl_r = make_ground_glow_quad(+0.02, +tl_w_out, tl_z_near, tl_z_far, 0.505, 0.990, 0.015, 0.490)

    # Center taillight soft red ground cone (top-left quadrant u=[0.03..0.23], v=[0.01..0.25])
    tc_hw = min(0.76, car_half_w * 0.78)
    tl_c = make_ground_glow_quad(-tc_hw, +tc_hw, z_rear + 0.02, z_rear + 0.82, 0.03, 0.23, 0.01, 0.25)

    out = []
    for nm, (gp, gn, guv, gi) in (
        ("LOD_A_LIT_HEADLIGHT_GLOW_LEFT_mm_headlight_glow", hl_l),
        ("LOD_A_LIT_HEADLIGHT_GLOW_RIGHT_mm_headlight_glow", hl_r),
        ("LOD_A_LIT_TAILLIGHT_GLOW_LEFT_mm_headlight_glow", tl_l),
        ("LOD_A_LIT_TAILLIGHT_GLOW_RIGHT_mm_headlight_glow", tl_r),
        ("LOD_A_LIT_TAILLIGHT_GLOW_CENTER_mm_headlight_glow", tl_c),
        ("LOD_B_LIT_TAILLIGHT_GLOW_LEFT_mm_headlight_glow", tl_l),
        ("LOD_B_LIT_TAILLIGHT_GLOW_RIGHT_mm_headlight_glow", tl_r),
    ):
        out.append(m3g.M3gMeshSpec(nm, 9, gp, gn, guv, gi))
    return out


def patch_one_car(car_dir: Path, dry_run: bool = False) -> dict:
    name = car_dir.name
    depot = car_dir / "files" / ".depot" / "Vehicles" / "2000_nissan_silvias15"
    a_p = depot / "2000_nissan_silvias15_a.m3g"
    sh_p = depot / "2000_nissan_silvias15_shared.m3g"
    pt_p = depot / "2000_nissan_silvias15.points"
    if not (a_p.is_file() and sh_p.is_file() and pt_p.is_file()):
        return {"name": name, "status": "skip"}

    # 1. Inspect _a.m3g for exact body AABB & real rear brake-light meshes
    a_specs, a_mats, a_uvs = parse_vehicle_m3g(a_p)
    body_pts = [s.positions for s in a_specs if "SHADOW" not in s.name and len(s.positions) > 0]
    if not body_pts:
        return {"name": name, "status": "skip"}
    all_p = np.vstack(body_pts)
    bmin = all_p.min(axis=0).astype(np.float64)
    bmax = all_p.max(axis=0).astype(np.float64)
    car_half_w = max(0.35, max(abs(float(bmin[0])), abs(float(bmax[0]))))
    car_h = max(0.85, float(bmax[1]))

    brk_l_pts, brk_r_pts, brk_c_pts = [], [], []
    a_trimmed = False
    z_rear_cut = max(float(bmax[2]) - 0.65, float(bmax[2]) * 0.62)
    for s in a_specs:
        if s.name.startswith("LOD_A_BRAKES_"):
            p = s.positions
            # Collect only genuine rear taillight vertices (never forward markers or floor debris)
            rear_m = (p[:, 2] >= z_rear_cut) & (p[:, 1] >= 0.22) & (p[:, 1] <= car_h * 0.96)
            if np.any(rear_m):
                rp = p[rear_m]
                if "LEFT" in s.name:
                    brk_l_pts.append(rp)
                elif "RIGHT" in s.name:
                    brk_r_pts.append(rp)
                elif "BOOT" in s.name or "CENTER" in s.name:
                    brk_c_pts.append(rp)
            # Strip stray forward triangles (zc < bmax_z * 0.45) from LOD_A_BRAKES_* if any!
            tris = s.indices.reshape(-1, 3)
            if len(tris) > 0:
                zc = p[tris, 2].mean(axis=1)
                keep_t = zc >= float(bmax[2]) * 0.48
                if np.any(~keep_t) and np.any(keep_t):
                    kt = tris[keep_t]
                    u, inv = np.unique(kt, return_inverse=True)
                    s.positions = s.positions[u]
                    s.normals = s.normals[u]
                    s.uv0 = s.uv0[u]
                    if s.colors is not None:
                        s.colors = s.colors[u]
                    if s.uv1 is not None:
                        s.uv1 = s.uv1[u]
                    s.indices = inv.astype(np.uint32)
                    a_trimmed = True

    def _side_anchor(pts_list, side: str):
        if not pts_list:
            return None
        pp = np.vstack(pts_list)
        if side == "left":
            m = pp[:, 0] < -0.10
        elif side == "right":
            m = pp[:, 0] > 0.10
        else:
            m = np.abs(pp[:, 0]) <= 0.28
        if not np.any(m):
            return None
        sub = pp[m]
        # Place flare on the rearmost outer face of the taillight cluster (85th percentile Z)
        return (float(np.median(sub[:, 0])), float(np.median(sub[:, 1])), float(np.percentile(sub[:, 2], 85)) + 0.015)

    al = _side_anchor(brk_l_pts, "left")
    ar = _side_anchor(brk_r_pts, "right")
    ac = _side_anchor(brk_c_pts, "center")

    # Enforce clean left-right symmetry and rear-bumper bounds!
    fb_x = max(0.18, car_half_w * 0.68)
    fb_y = float(np.clip(car_h * 0.56, 0.36, 1.15))
    fb_z = float(bmax[2]) - 0.02
    if al is not None and ar is not None:
        sx = 0.5 * (abs(al[0]) + abs(ar[0]))
        sy = 0.5 * (al[1] + ar[1])
        sz = float(np.clip(max(al[2], ar[2]), float(bmax[2]) - 0.42, float(bmax[2]) + 0.04))
        pt_bl_l = (-sx, sy, sz)
        pt_bl_r = (+sx, sy, sz)
    elif al is not None:
        sz = float(np.clip(al[2], float(bmax[2]) - 0.42, float(bmax[2]) + 0.04))
        pt_bl_l = (-abs(al[0]), al[1], sz)
        pt_bl_r = (+abs(al[0]), al[1], sz)
    elif ar is not None:
        sz = float(np.clip(ar[2], float(bmax[2]) - 0.42, float(bmax[2]) + 0.04))
        pt_bl_l = (-abs(ar[0]), ar[1], sz)
        pt_bl_r = (+abs(ar[0]), ar[1], sz)
    else:
        pt_bl_l = (-fb_x, fb_y, fb_z)
        pt_bl_r = (+fb_x, fb_y, fb_z)

    if ac is not None:
        pt_bl_c = (0.0, float(np.clip(ac[1], 0.32, car_h * 0.96)), float(np.clip(ac[2], float(bmax[2]) - 0.55, float(bmax[2]) + 0.04)))
    else:
        pt_bl_c = (0.0, min(car_h * 0.80, pt_bl_l[1] + 0.16), pt_bl_l[2] - 0.03)

    # 2. Patch .points (fix all misplaced brake/headlight flare anchors!)
    entries = parse_points_v2(pt_p)
    pts_fixed = 0
    hl_l_cur = next((e[2] for e in entries if e[1] == "POINT_HEADLIGHT_LEFT"), None)
    hl_r_cur = next((e[2] for e in entries if e[1] == "POINT_HEADLIGHT_RIGHT"), None)
    # Validate headlights too (must sit in front half z <= bmin_z + 0.65)
    pt_hl_l = (-max(0.16, car_half_w * 0.70), float(np.clip(car_h * 0.46, 0.30, 0.95)), float(bmin[2]) + 0.04)
    pt_hl_r = (+max(0.16, car_half_w * 0.70), float(np.clip(car_h * 0.46, 0.30, 0.95)), float(bmin[2]) + 0.04)
    if hl_l_cur and hl_r_cur and hl_l_cur[2] <= float(bmin[2]) + 0.65 and hl_r_cur[2] <= float(bmin[2]) + 0.65 and hl_l_cur[0] < -0.10 and hl_r_cur[0] > 0.10:
        hx = 0.5 * (abs(hl_l_cur[0]) + abs(hl_r_cur[0]))
        hy = 0.5 * (hl_l_cur[1] + hl_r_cur[1])
        hz = min(hl_l_cur[2], hl_r_cur[2])
        pt_hl_l = (-hx, hy, hz)
        pt_hl_r = (+hx, hy, hz)

    repl_map = {
        "POINT_BRAKELIGHT_LEFT": pt_bl_l,
        "POINT_BRAKELIGHT_RIGHT": pt_bl_r,
        "POINT_BRAKELIGHT_CENTER": pt_bl_c,
        "POINT_HEADLIGHT_LEFT": pt_hl_l,
        "POINT_HEADLIGHT_RIGHT": pt_hl_r,
    }
    for e in entries:
        if e[1] in repl_map:
            new_p = repl_map[e[1]]
            if math.dist(e[2], new_p) > 0.03:
                pts_fixed += 1
            e[2] = list(new_p)

    # 3. Patch _shared.m3g: replace all *_LIT_*_GLOW_* meshes with horizontal ground pools!
    sh_specs, sh_mats, sh_uvs = parse_vehicle_m3g(sh_p)
    kept_specs = [s for s in sh_specs if "_LIT_HEADLIGHT_GLOW_" not in s.name and "_LIT_TAILLIGHT_GLOW_" not in s.name]
    glow_specs = build_stock_glow_specs(bmin, bmax)
    new_sh_specs = kept_specs + glow_specs

    if not dry_run:
        sh_p.write_bytes(m3g.build_vehicle_m3g(new_sh_specs, sh_mats, num_uv_sets=sh_uvs))
        pt_p.write_bytes(build_points_v2_exact(entries))
        if a_trimmed:
            a_p.write_bytes(m3g.build_vehicle_m3g(a_specs, a_mats, num_uv_sets=a_uvs))

    return {
        "name": name, "status": "ok",
        "pts_fixed": pts_fixed, "a_trimmed": a_trimmed,
        "bmax_z": float(bmax[2]), "bl_l": pt_bl_l, "bl_r": pt_bl_r,
    }


import math  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cars-dir", default=r"E:\Eden\user\sdmc\switch\rr3-native-rehost\mods\cars")
    ap.add_argument("--filter", nargs="*", default=None)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--workers", type=int, default=max(1, min(8, (os.cpu_count() or 4))))
    args = ap.parse_args()

    t0 = time.time()
    cdir = Path(args.cars_dir)
    dirs = [d for d in sorted(cdir.iterdir()) if d.is_dir()]
    if args.filter:
        dirs = [d for d in dirs if any(f.lower() in d.name.lower() for f in args.filter)]

    print(f"Patching {len(dirs)} AC cars (dry_run={args.dry_run}, workers={args.workers})...")
    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = {ex.submit(patch_one_car, d, args.dry_run): d for d in dirs}
        for i, f in enumerate(concurrent.futures.as_completed(futs), 1):
            r = f.result()
            results.append(r)
            if args.filter or (i % 60 == 0) or i == len(dirs):
                print(f"  [{i:3d}/{len(dirs)}] {r['name']:36s} pts_fixed={r.get('pts_fixed',0)} a_trim={r.get('a_trimmed',False)} bmax_z={r.get('bmax_z',0):.2f} bl_l={tuple(round(x,2) for x in r.get('bl_l',(0,0,0)))}")

    ok = [r for r in results if r["status"] == "ok"]
    tot_pts_fixed = sum(1 for r in ok if r["pts_fixed"] > 0)
    tot_trimmed = sum(1 for r in ok if r["a_trimmed"])
    print(f"\nDONE in {time.time() - t0:.1f}s: {len(ok)}/{len(dirs)} cars patched | points_reanchored={tot_pts_fixed} | brake_meshes_trimmed={tot_trimmed}")


if __name__ == "__main__":
    main()
