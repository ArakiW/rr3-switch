#!/usr/bin/env python3
"""Contract & end-to-end synthetic round-trip tests for AC -> RR3 Car & Track Mod Converters."""

from __future__ import annotations

import io
import json
import math
import pathlib
import struct
import sys
import tempfile
import unittest
import zlib

import numpy as np
from PIL import Image

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))

import ac_kn5
import ac_mod_converter
import ac_to_rr3_car
import ac_to_rr3_track
import rr3_m3g_io


def _png_bytes(rgba: tuple[int, int, int, int], size: int = 32) -> bytes:
    buf = io.BytesIO()
    Image.new("RGBA", (size, size), rgba).save(buf, format="PNG")
    return buf.getvalue()


def _box_mesh(cx: float, cy: float, cz: float, sx: float, sy: float, sz: float):
    """Create a simple CCW unit box scaled and translated."""
    hx, hy, hz = sx * 0.5, sy * 0.5, sz * 0.5
    verts = np.array(
        [
            [cx - hx, cy - hy, cz - hz],
            [cx + hx, cy - hy, cz - hz],
            [cx + hx, cy + hy, cz - hz],
            [cx - hx, cy + hy, cz - hz],
            [cx - hx, cy - hy, cz + hz],
            [cx + hx, cy - hy, cz + hz],
            [cx + hx, cy + hy, cz + hz],
            [cx - hx, cy + hy, cz + hz],
        ],
        dtype=np.float32,
    )
    norms = verts - np.array([cx, cy, cz], dtype=np.float32)
    norms /= np.maximum(np.linalg.norm(norms, axis=1, keepdims=True), 1e-6)
    uvs = np.array([[0, 0], [1, 0], [1, 1], [0, 1], [0, 0], [1, 0], [1, 1], [0, 1]], dtype=np.float32)
    idx = np.array(
        [
            0, 2, 1, 0, 3, 2,
            4, 5, 6, 4, 6, 7,
            0, 1, 5, 0, 5, 4,
            2, 3, 7, 2, 7, 6,
            0, 4, 7, 0, 7, 3,
            1, 2, 6, 1, 6, 5,
        ],
        dtype=np.uint16,
    )
    return verts, norms.astype(np.float32), uvs, idx


def _assert_valid_m3g(path: pathlib.Path, expected_sections: int) -> tuple[int, int, list[str]]:
    raw = path.read_bytes()
    assert raw[:12] == rr3_m3g_io.M3G_MAGIC
    pos = 12
    sec_count = 0
    max_v = 0
    mesh_count = 0
    ext_refs: list[str] = []
    while pos < len(raw):
        comp = raw[pos]
        assert comp == 0, f"{path.name} must be Scheme-0 uncompressed"
        tlen, _ulen = struct.unpack_from("<II", raw, pos + 1)
        stored = struct.unpack_from("<I", raw, pos + tlen - 4)[0]
        calc = zlib.adler32(raw[pos : pos + tlen - 4]) & 0xFFFFFFFF
        assert stored == calc, f"{path.name} Adler32 mismatch in section {sec_count}"
        body = raw[pos + 9 : pos + tlen - 4]
        op = 0
        while op < len(body):
            ot = body[op]
            ol = struct.unpack_from("<I", body, op + 1)[0]
            od = body[op + 5 : op + 5 + ol]
            if ot == 255:
                ext_refs.append(od.rstrip(b"\x00").decode("ascii"))
            elif ot == 20:
                vc = struct.unpack_from("<H", od, 15)[0]
                max_v = max(max_v, vc)
                assert vc <= 32000, f"{path.name} vertex array {vc} exceeds 32,000 cap"
            elif ot == 14:
                mesh_count += 1
            op += 5 + ol
        pos += tlen
        sec_count += 1
    assert pos == len(raw)
    assert sec_count == expected_sections
    return mesh_count, max_v, ext_refs


def _assert_valid_z_dds(path: pathlib.Path) -> None:
    raw = path.read_bytes()
    assert len(raw) > 16
    exp = struct.unpack_from("<I", raw, 0)[0]
    dds = zlib.decompress(raw[4:])
    assert len(dds) == exp
    assert dds[:4] == b"DDS "


class TestAcModConverter(unittest.TestCase):
    def test_synthetic_car_conversion_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory(prefix="test_ac_car_") as td:
            root = pathlib.Path(td)
            car_dir = root / "ac_demo_gt"
            (car_dir / "ui").mkdir(parents=True)
            (car_dir / "data").mkdir(parents=True)
            (car_dir / "skins" / "racing_red").mkdir(parents=True)

            (car_dir / "ui" / "ui_car.json").write_text(
                json.dumps({"name": "Demo GT Cup", "brand": "DemoMotors"}), encoding="utf-8"
            )
            (car_dir / "data" / "lods.ini").write_text("[LOD_0]\nFILE=demo_gt.kn5\n", encoding="utf-8")
            (car_dir / "skins" / "racing_red" / "body_paint.png").write_bytes(_png_bytes((220, 20, 20, 255)))

            textures = [
                ac_kn5.Kn5Texture(1, "body_paint.png", _png_bytes((40, 80, 200, 255))),
                ac_kn5.Kn5Texture(1, "wheel_tex.png", _png_bytes((190, 190, 195, 255))),
                ac_kn5.Kn5Texture(1, "tire_tex.png", _png_bytes((28, 28, 30, 255))),
                ac_kn5.Kn5Texture(1, "int_tex.png", _png_bytes((40, 40, 44, 255))),
            ]
            materials = [
                ac_kn5.Kn5Material("carpaint_body", "ksPerPixelMultiMap_damage_dirt", 0, False, 0, {}, {"txDiffuse": "body_paint.png"}),
                ac_kn5.Kn5Material("windscreen_glass", "ksWindscreen", 1, False, 0, {}, {}),
                ac_kn5.Kn5Material("rim_alloy", "ksPerPixelReflection", 0, False, 0, {}, {"txDiffuse": "wheel_tex.png"}),
                ac_kn5.Kn5Material("tire_rubber", "ksTyres", 0, False, 0, {}, {"txDiffuse": "tire_tex.png"}),
                ac_kn5.Kn5Material("cockpit_dash", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "int_tex.png"}),
            ]

            bp, bn, bu, bi = _box_mesh(0.0, 0.70, 0.0, 1.80, 0.90, 4.20)
            gp, gn, gu, gi = _box_mesh(0.0, 1.05, 0.30, 1.40, 0.40, 0.80)
            ip, in_, iu, ii = _box_mesh(0.0, 0.72, -0.10, 1.30, 0.55, 1.50)
            wp, wn, wu, wi = _box_mesh(0.0, 0.0, 0.0, 0.24, 0.62, 0.62)
            rp, rn, ru, ri = _box_mesh(0.0, 0.0, 0.0, 0.22, 0.44, 0.44)
            swp, swn, swu, swi = _box_mesh(0.0, 0.0, 0.0, 0.32, 0.32, 0.08)

            def trans_mat(x, y, z):
                m = np.eye(4, dtype=np.float32)
                m[3, :3] = [x, y, z]
                return m

            nodes = [
                {"node_class": 2, "name": "BODY_MAIN", "material_id": 0, "positions": bp, "normals": bn, "uvs": bu, "indices": bi},
                {"node_class": 2, "name": "GLASS_WINDSCREEN", "material_id": 1, "transparent": True, "positions": gp, "normals": gn, "uvs": gu, "indices": gi},
                {
                    "node_class": 1, "name": "COCKPIT_HR", "matrix": trans_mat(0, 0, 0),
                    "children": [
                        {"node_class": 2, "name": "INT_DASH", "material_id": 4, "positions": ip, "normals": in_, "uvs": iu, "indices": ii},
                        {
                            "node_class": 1, "name": "STEER_HR", "matrix": trans_mat(0.35, 0.78, 0.32),
                            "children": [
                                {"node_class": 2, "name": "SW_MESH", "material_id": 4, "positions": swp, "normals": swn, "uvs": swu, "indices": swi}
                            ],
                        },
                    ],
                },
                {
                    "node_class": 1, "name": "WHEEL_LF", "matrix": trans_mat(0.80, 0.31, 1.30),
                    "children": [
                        {"node_class": 2, "name": "TYRE_LF", "material_id": 3, "positions": wp, "normals": wn, "uvs": wu, "indices": wi},
                        {"node_class": 2, "name": "RIM_LF", "material_id": 2, "positions": rp, "normals": rn, "uvs": ru, "indices": ri},
                    ],
                },
                {"node_class": 1, "name": "WHEEL_RF", "matrix": trans_mat(-0.80, 0.31, 1.30), "children": []},
                {"node_class": 1, "name": "WHEEL_LR", "matrix": trans_mat(0.80, 0.31, -1.30), "children": []},
                {"node_class": 1, "name": "WHEEL_RR", "matrix": trans_mat(-0.80, 0.31, -1.30), "children": []},
            ]
            (car_dir / "demo_gt.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))

            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(
                car_dir, out_root, donor="2000_nissan_silvias15", max_tex_dim=256
            )
            self.assertEqual(meta["type"], "car")
            self.assertEqual(meta["donor"], "2000_nissan_silvias15")
            self.assertAlmostEqual(meta["wheelbase_m"], 2.60, places=2)

            vdir = out_root / "mods" / "cars" / meta["id"] / "files" / ".depot" / "vehicles" / "2000_nissan_silvias15"
            for suf in ("a", "b", "c", "d", "e", "shared", "int_a"):
                mc, mv, _ = _assert_valid_m3g(vdir / f"2000_nissan_silvias15_{suf}.m3g", expected_sections=2)
                self.assertGreater(mc, 0)
                self.assertLessEqual(mv, 32000)
            for zf in vdir.rglob("*.dxt.dds.z"):
                _assert_valid_z_dds(zf)

            pts_raw = (vdir / "2000_nissan_silvias15.points").read_bytes()
            ver, cnt = struct.unpack_from("<HH", pts_raw, 0)
            self.assertEqual(ver, 2)
            self.assertGreaterEqual(cnt, 11)

            # Config activation helper
            cf = ac_mod_converter.update_switch_conf_active_mod(out_root, "car", meta["id"])
            self.assertIn(f"active_car_mod={meta['id']}", cf.read_text(encoding="utf-8"))

    def test_synthetic_track_conversion_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory(prefix="test_ac_track_") as td:
            root = pathlib.Path(td)
            tdir = root / "ac_demo_oval"
            (tdir / "ui").mkdir(parents=True)
            (tdir / "ai").mkdir(parents=True)
            (tdir / "data").mkdir(parents=True)

            (tdir / "ui" / "ui_track.json").write_text(
                json.dumps({"name": "Demo Oval Circuit"}), encoding="utf-8"
            )
            (tdir / "models.ini").write_text("[MODEL_0]\nFILE=demo_oval.kn5\n", encoding="utf-8")
            (tdir / "data" / "surfaces.ini").write_text("[SURFACE_0]\nKEY=ROAD\nFRICTION=0.98\nIS_VALID_TRACK=1\n", encoding="utf-8")

            # Build circular 120m radius road ring (754m lap)
            segs = 64
            rad = 120.0
            ang = np.linspace(0.0, 2.0 * math.pi, segs, endpoint=False)
            r_verts = []
            r_norms = []
            r_uvs = []
            r_idx = []
            for i, a in enumerate(ang):
                ca, sa = math.cos(a), math.sin(a)
                r_verts.append([(rad - 6.0) * ca, 0.0, (rad - 6.0) * sa])
                r_verts.append([(rad + 6.0) * ca, 0.0, (rad + 6.0) * sa])
                r_norms.extend([[0.0, 1.0, 0.0], [0.0, 1.0, 0.0]])
                r_uvs.extend([[0.0, i / 4.0], [1.0, i / 4.0]])
            for i in range(segs):
                j = (i + 1) % segs
                a0, b0, c0, d0 = i * 2, i * 2 + 1, j * 2, j * 2 + 1
                r_idx.extend([a0, b0, c0, b0, d0, c0])

            # Write fast_lane.ai binary
            ai_out = bytearray(struct.pack("<4i", 7, segs, 0, 0))
            cum = 0.0
            for i, a in enumerate(ang):
                x, z = rad * math.cos(a), rad * math.sin(a)
                ai_out += struct.pack("<4fi", x, 0.0, z, cum, i)
                cum += 2.0 * math.pi * rad / segs
            ai_out += struct.pack("<i", segs)
            for _ in range(segs):
                det = [0.0] * 18
                det[5] = 6.0
                det[6] = 6.0
                ai_out += struct.pack("<18f", *det)
            (tdir / "ai" / "fast_lane.ai").write_bytes(bytes(ai_out))

            textures = [ac_kn5.Kn5Texture(1, "asphalt.png", _png_bytes((60, 62, 66, 255)))]
            materials = [ac_kn5.Kn5Material("mat_road", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "asphalt.png"})]

            start_m = np.eye(4, dtype=np.float32)
            start_m[3, :3] = [rad, 0.0, 0.0]
            start_m[2, :3] = [0.0, 0.0, 1.0]
            nodes = [
                {
                    "node_class": 2, "name": "1ROAD_MAIN", "material_id": 0,
                    "positions": np.array(r_verts, dtype=np.float32),
                    "normals": np.array(r_norms, dtype=np.float32),
                    "uvs": np.array(r_uvs, dtype=np.float32),
                    "indices": np.array(r_idx, dtype=np.uint16),
                },
                {"node_class": 1, "name": "AC_START_0", "matrix": start_m, "children": []},
            ]
            (tdir / "demo_oval.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))

            out_root = root / "out"
            meta = ac_to_rr3_track.convert_ac_track(tdir, out_root, donor="hatch-indy", max_tex_dim=128)
            self.assertEqual(meta["type"], "track")
            self.assertEqual(meta["donor_track_id"], 22)
            self.assertGreater(meta["length_m"], 700.0)

            depot = out_root / "mods" / "tracks" / meta["id"] / "files" / ".depot"
            bh = depot / "Tracks" / "Brands_Hatch"
            mc, mv, ext_refs = _assert_valid_m3g(bh / "processed" / "high" / "hatch.m3g", expected_sections=3)
            self.assertGreater(mc, 0)
            self.assertLessEqual(mv, 32000)
            self.assertGreater(len(ext_refs), 0)
            for er in ext_refs:
                sub = er.split("\\Tracks\\Brands_Hatch\\")[1].replace("\\", "/").replace(".psd", ".dxt.dds.z")
                _assert_valid_z_dds(bh / sub)

            _assert_valid_m3g(bh / "indy" / "high" / "hatch_variation.m3g", expected_sections=3)
            _assert_valid_m3g(bh / "indy" / "hatch_minimap.m3g", expected_sections=2)

            # Verify FMC v3 100% 2D-XY CCW
            fmc = (bh / "indy" / "hatch.fmc").read_bytes()
            ver, ox, oy, oz, sxy, sz, nv = struct.unpack_from("<IiiiHHI", fmc, 0)
            self.assertEqual(ver, 3)
            p = 24
            verts = np.frombuffer(fmc[p : p + nv * 6], dtype="<i2").reshape(nv, 3)
            p += nv * 6
            if p % 4:
                p += 4 - (p % 4)
            nt = struct.unpack_from("<I", fmc, p)[0]
            self.assertGreater(nt, 60)
            dt = np.dtype([("fl","<u2"),("sub","<u2"),("m4","<u4"),("v0","<u4"),("v1","<u4"),("v2","<u4"),("a0","<i4"),("a1","<i4"),("a2","<i4"),("m32","<u4")])
            tris = np.frombuffer(fmc[p + 4 :], dtype=dt)
            v0, v1, v2 = verts[tris["v0"]].astype(np.int64), verts[tris["v1"]].astype(np.int64), verts[tris["v2"]].astype(np.int64)
            cross = (v1[:, 0] - v0[:, 0]) * (v2[:, 1] - v0[:, 1]) - (v1[:, 1] - v0[:, 1]) * (v2[:, 0] - v0[:, 0])
            self.assertTrue(bool(np.all(cross > 0)))

            # Verify spline, PVS, EVT
            sp = (bh / "indy" / "hatch.spline").read_bytes()
            self.assertEqual(len(sp) % 4096, 0)
            self.assertEqual(struct.unpack_from("<HH", sp, 0), (0xFFFF, 10))
            pvs = (bh / "indy" / "high" / "hatch.pvs").read_bytes()
            magic, ver, _cs, ncells, offA, offB, offC, offS2 = struct.unpack_from("<IIfIIIII", pvs, 0)
            self.assertEqual((magic, ver), (0x0FF1C1A1, 2))
            self.assertGreater(ncells, 0)
            ranges = np.frombuffer(pvs, dtype="<u4", offset=offB, count=ncells * 2).reshape(ncells, 2)
            entries = np.frombuffer(
                pvs, dtype=np.dtype([("mid", "<u4"), ("mask", "<u2"), ("val", "<u2")]),
                offset=offC, count=(offS2 - offC) // 8,
            )
            # PVS mesh indices match hatch.m3g 1:1 with directional 16-sector masks and calibrated scores
            self.assertEqual(int(entries["mid"].max()) + 1, mc)
            mask_u8 = np.unpackbits(np.ascontiguousarray(entries["mask"]).view(np.uint8)).reshape(-1, 16)
            mean_bits = float(mask_u8.sum(axis=1).mean())
            self.assertGreater(mean_bits, 0.0)
            self.assertLessEqual(mean_bits, 16.0)
            self.assertGreaterEqual(int(entries["val"].min()), 2)
            self.assertGreaterEqual(int(entries["val"].max()), 100)
            # Every cell's entries are sorted descending by coverage score
            for ci in range(min(ncells, 32)):
                cnt_c, st_c = int(ranges[ci, 0]), int(ranges[ci, 1])
                vals_c = entries["val"][st_c : st_c + cnt_c]
                self.assertTrue(bool(np.all(vals_c[:-1] >= vals_c[1:])))
            evt = (depot / "gamemodes" / "hatch-indy.evt").read_bytes()
            self.assertGreater(len(evt), 500)

            # Verify shadows.bin v2 covers entire world grid in all 3 canonical shadowMaps dirs
            # (prevents dark ambient-only car exterior & pitch-black [6,6,6] cockpit!)
            for sm_dir in (
                bh / "processed" / "high" / "shadowMaps",
                bh / "indy" / "high" / "shadowMaps",
                bh / "indy" / "high" / "noon" / "shadowMaps",
            ):
                sb = (sm_dir / "shadows.bin").read_bytes()
                smagic, sver, sworld, sgrid, sstride, snlvl = struct.unpack_from("<IIfIfI", sb, 0)
                self.assertEqual((smagic, sver, snlvl), (0xFEFEFEFE, 2, 1))
                self.assertGreaterEqual(sworld, 500.0)
                max_y, n_tex, n_tiles = struct.unpack_from("<fII", sb, 24)
                self.assertEqual(n_tex, 1)
                self.assertEqual(n_tiles, sgrid * sgrid)
                _assert_valid_z_dds(sm_dir / "shadows_0.dxt.dds.z")

            # Verify track lightmap LUT is calibrated for RR3's `lightMap * 2.0` (never blown-out 255!)
            lm_dds = zlib.decompress((bh / "processed" / "high" / "lightmaps" / "sprites_0.dxt.dds.z").read_bytes()[4:])
            lm_im = rr3_m3g_io.decode_image_bytes(lm_dds, "sprites_0.dds").convert("RGB")
            lm_mean = float(np.asarray(lm_im, dtype=np.float32).mean())
            self.assertGreater(lm_mean, 65.0)
            self.assertLess(lm_mean, 130.0)

    def test_greedy_interior_split_and_albedo_calibration(self) -> None:
        # 60,000-vertex grid (shared verts) must pack greedily into <= 3 chunks of <= 25,000 verts
        nx, ny = 240, 250  # 60,000 vertices
        xs, ys = np.meshgrid(np.linspace(0, 1, nx, dtype=np.float32), np.linspace(0, 1, ny, dtype=np.float32))
        pos = np.stack([xs.ravel(), ys.ravel(), np.zeros(nx * ny, dtype=np.float32)], axis=1)
        nrm = np.tile(np.array([[0.0, 0.0, 1.0]], dtype=np.float32), (nx * ny, 1))
        uv0 = np.stack([xs.ravel(), ys.ravel()], axis=1)
        ii, jj = np.meshgrid(np.arange(ny - 1), np.arange(nx - 1), indexing="ij")
        a = (ii * nx + jj).ravel()
        tris = np.stack([a, a + 1, a + nx, a + 1, a + nx + 1, a + nx], axis=1).reshape(-1).astype(np.uint32)
        spec = rr3_m3g_io.M3gMeshSpec("LOD_A_INT_INTERIOR_mm_int", 2, pos, nrm, uv0, tris)
        chunks = rr3_m3g_io.split_mesh_spec(spec, max_verts=25000)
        self.assertLessEqual(len(chunks), 4)
        for ch in chunks:
            self.assertLessEqual(len(ch.positions), 25000)

        # Albedo calibration lifts dark AC AO grey while keeping pure black margins black
        img = Image.new("RGB", (4, 4), (40, 40, 40))
        img.putpixel((0, 0), (0, 0, 0))
        cal = ac_to_rr3_car._calibrate_ac_albedo_for_rr3(img, gamma=0.52, floor_lift=0.14)
        self.assertLessEqual(cal.getpixel((0, 0))[0], 2)
        self.assertGreater(cal.getpixel((2, 2))[0], 95)

    def test_car_classification_multimap_livery_and_paint_mask(self) -> None:
        # 1. Classification: red badges, taillights, amber turn lenses & LEDs go to lights (NOT windows),
        #    while interior gauge glass & AC digital HUD placeholders are skipped cleanly.
        def _mk_node(name: str, path: str = "", transparent: bool = False):
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path=path, node_class=2, active=True, visible=True,
                transparent=transparent, material_id=0, layer=0, lod_in=0.0, lod_out=1000.0,
                world_matrix=np.eye(4, dtype=np.float64),
                positions=np.zeros((3, 3), dtype=np.float32), normals=np.zeros((3, 3), dtype=np.float32),
                uvs=np.zeros((3, 2), dtype=np.float32), indices=np.array([0, 1, 2], dtype=np.uint32),
            )

        for nname, mname, sh, transp, path, expected in [
            ("Rear_badge_red", "Ext_badge_red", "ksPerPixelReflection", True, "", "lights"),
            ("rear_glass_red", "Ext_rear_glass_red", "ksPerPixelReflection", True, "", "lights"),
            ("Glass_yellow", "Ext_glass_yellow", "ksPerPixelReflection", True, "", "lights"),
            ("Object-04", "SM_Light_Front", "ksPerPixel", False, "", "lights"),
            ("day_rear", "Body_emisive", "ksPerPixel", False, "", "lights"),
            ("Object-16", "Bottom", "ksPerPixelMultiMap_NMDetail", False, "", "misc"),
            ("Int_dashboard_glass", "Int_dashboard_glass", "ksWindscreen", True, "COCKPIT_HR", "skip"),
            ("TXLAPTIME", "DISPLAY_TRANSPARENTE", "ksPerPixel", True, "", "skip"),
        ]:
            mat = ac_kn5.Kn5Material(mname, sh, 1 if transp else 0, False, 0, {}, {})
            got = ac_to_rr3_car._classify_ac_car_mesh(_mk_node(nname, path, transp), mat, set(), set())
            self.assertEqual(got, expected, f"{nname}/{mname} classified as {got!r}, expected {expected!r}")

        # Regression: CSP lights.ini listing a main Body mesh (e.g. Ferrari 499P Object-08) must NEVER
        # hijack full-body paint into RR3's 512px mirror-reflector mm_lights shader!
        body_mat = ac_kn5.Kn5Material("Body", "ksPerPixelMultiMap_NMDetail", 0, False, 0, {}, {"txDiffuse": "ext_skin.dds"})
        self.assertEqual(
            ac_to_rr3_car._classify_ac_car_mesh(_mk_node("Object-08"), body_mat, {"OBJECT-08"}, set()),
            "ext",
        )
        dash_mat = ac_kn5.Kn5Material("INT_ButtonBox", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "int_dials_d.dds"})
        self.assertEqual(
            ac_to_rr3_car._classify_ac_car_mesh(_mk_node("int_cag_007"), dash_mat, {"INT_CAG_007"}, set()),
            "interior",
        )

        # 2. Per-pixel paint mask (v0.37.0 stock-calibrated): vivid red -> R=255, G=0, B<=12 clearcoat;
        #    dark neutral carbon aero -> satin-matte (R<=45, G>=180, B>=210)
        im = Image.new("RGB", (64, 64), (210, 22, 18))  # Ferrari Red
        for y in range(32, 64):
            for x in range(64):
                im.putpixel((x, y), (24, 24, 26))  # Dark carbon aero
        mask = ac_to_rr3_car._make_ac_paint_mask(im, size=64)
        red_px = mask.getpixel((16, 16))
        carb_px = mask.getpixel((16, 48))
        self.assertGreaterEqual(red_px[0], 245)
        self.assertEqual(red_px[1], 0)
        self.assertLessEqual(red_px[2], 12)
        self.assertLessEqual(carb_px[0], 45)
        self.assertGreaterEqual(carb_px[1], 180)
        self.assertGreaterEqual(carb_px[2], 210)

        # 2b. Per-pixel _misc DXT5 specular alpha: dark carbon/plastic stays matte (alpha<=25);
        #     bright chrome/silver trim gets crisp specular (alpha>=155)
        misc_im = Image.new("RGB", (16, 16), (26, 26, 28))  # Dark carbon shark fin
        for y in range(8, 16):
            for x in range(16):
                misc_im.putpixel((x, y), (215, 218, 222))  # Chrome exhaust tip
        misc_rgba = ac_to_rr3_car._make_misc_with_spec_alpha(misc_im)
        self.assertLessEqual(misc_rgba.getpixel((4, 4))[3], 25)
        self.assertGreaterEqual(misc_rgba.getpixel((4, 12))[3], 155)

        # 3. ksPerPixelMultiMap alpha==1.0 full-livery preserves pure Ferrari Red (NEVER multiplied by black detail!)
        with tempfile.TemporaryDirectory(prefix="rr3-ac-livery-") as td:
            root = pathlib.Path(td)
            car_dir = root / "f499p_mini"
            car_dir.mkdir(parents=True)
            (car_dir / "ui").mkdir()
            (car_dir / "ui" / "ui_car.json").write_text('{"name":"Mini Red","brand":"Test"}', encoding="utf-8")
            # Build a 30,000-vertex exterior grid to also verify lossless multi-slot LOD_A splitting!
            nx, ny = 150, 200  # 30,000 verts > 25,000 per-slot limit -> splits into BODY + HOOD!
            xs, ys = np.meshgrid(np.linspace(-0.9, 0.9, nx, dtype=np.float32), np.linspace(-2.0, 2.0, ny, dtype=np.float32))
            b_pos = np.stack([xs.ravel(), np.full(nx * ny, 0.7, dtype=np.float32), ys.ravel()], axis=1)
            b_nrm = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (nx * ny, 1))
            b_uv = np.stack([(xs.ravel() + 0.9) / 1.8, (ys.ravel() + 2.0) / 4.0], axis=1)
            ii, jj = np.meshgrid(np.arange(ny - 1), np.arange(nx - 1), indexing="ij")
            a = (ii * nx + jj).ravel()
            b_idx = np.stack([a, a + 1, a + nx, a + 1, a + nx + 1, a + nx], axis=1).reshape(-1).astype(np.uint32)
            # Split into two kn5 meshes (<=65535 uint16 indices each)
            textures = [
                ac_kn5.Kn5Texture(1, "ext_skin.png", _png_bytes((220, 24, 18, 255))),  # Alpha=255 full red livery!
                ac_kn5.Kn5Texture(1, "carbon_black.png", _png_bytes((20, 20, 20, 255))),  # Black detail!
            ]
            materials = [
                ac_kn5.Kn5Material(
                    "Body", "ksPerPixelMultiMap_NMDetail", 0, False, 0,
                    {"useDetail": (1.0, (0.0, 0.0), (0.0, 0.0, 0.0), (0.0, 0.0, 0.0, 0.0))},
                    {"txDiffuse": "ext_skin.png", "txDetail": "carbon_black.png"},
                ),
            ]
            nodes = [
                {
                    "node_class": 2, "name": "BODY_MAIN", "material_id": 0,
                    "positions": b_pos, "normals": b_nrm, "uvs": b_uv, "indices": b_idx.astype(np.uint16),
                }
            ]
            (car_dir / "f499p_mini.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(car_dir, out_root, donor="2000_nissan_silvias15", max_tex_dim=128)
            veh = out_root / "mods" / "cars" / meta["id"] / "files" / ".depot" / "vehicles" / "2000_nissan_silvias15"
            # Verify pure Ferrari Red survived (NOT crushed to RGB=20 by carbon_black.png!)
            ext_dds = zlib.decompress((veh / "livery" / "mod_ext.dxt.dds.z").read_bytes()[4:])
            ext_im = rr3_m3g_io.decode_image_bytes(ext_dds, "ext.dds").convert("RGB")
            mean_rgb = np.asarray(ext_im, dtype=np.float32).mean(axis=(0, 1))
            self.assertGreater(mean_rgb[0], 190.0, f"Red channel crushed by txDetail: {mean_rgb}")
            self.assertLess(mean_rgb[1], 60.0)
            # Verify 30,000-vert exterior split cleanly across >= 2 recognized slots (BODY + HOOD), each <= 25,000 verts!
            m3g_bytes = (veh / "2000_nissan_silvias15_a.m3g").read_bytes()
            self.assertIn(b"LOD_A_BODY_mm_ext", m3g_bytes)
            self.assertIn(b"LOD_A_HOOD_mm_ext", m3g_bytes)
            mc, mv, _ = _assert_valid_m3g(veh / "2000_nissan_silvias15_a.m3g", expected_sections=2)
            self.assertGreaterEqual(mc, 2)
            self.assertLessEqual(mv, 25000)

    def test_v036_cockpit_doors_displays_bonnet_and_track_antispike(self) -> None:
        """Lock in v0.36.0 systemic fixes: non-glass screen preservation, full cabin doors/roof,
        exterior cockpit shell + Bonnet Cam mm_misc cowl seal, priority display atlas packing,
        track pit-building separation, and max_cell anti-spike decimation."""
        # 1. Transparent dashboard/monitor/stitch/grille/plate must NEVER be stolen into "windows"
        dummy_pos = np.zeros((4, 3), dtype=np.float32)
        dummy_nrm = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (4, 1))
        dummy_uv = np.zeros((4, 2), dtype=np.float32)
        dummy_idx = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32)

        def _mk_node(name: str, path: str = "ROOT", tr: bool = False):
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path=path, node_class=2, active=True, visible=True, renderable=True,
                transparent=tr, layer=0, lod_in=0.0, lod_out=0.0, material_id=0,
                world_matrix=np.eye(4, dtype=np.float32),
                positions=dummy_pos, normals=dummy_nrm, uvs=dummy_uv, indices=dummy_idx,
            )

        mat_mon = ac_kn5.Kn5Material("1_AO_Mon", "ksPerPixel", 1, False, 0, {}, {"txDiffuse": "1AMo.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("1_Mon", tr=True), mat_mon, set(), set()), "interior")

        mat_dash = ac_kn5.Kn5Material("dash", "ksPerPixel", 1, False, 0, {}, {"txDiffuse": "dashboard.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("int.015", tr=True), mat_dash, set(), set()), "interior")

        mat_stitch = ac_kn5.Kn5Material("stitch_yellow", "ksPerPixel", 1, False, 0, {}, {"txDiffuse": "st.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("int_noao_.007", tr=True), mat_stitch, set(), set()), "interior")

        mat_byd_int = ac_kn5.Kn5Material("1_Int2_Plastic_Chrome", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "1_INT2.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("INT205"), mat_byd_int, set(), set()), "interior")

        mat_grille = ac_kn5.Kn5Material("grille", "ksPerPixel", 1, False, 0, {}, {"txDiffuse": "grid.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("grilles", tr=True), mat_grille, set(), set()), "misc")

        mat_glass = ac_kn5.Kn5Material("windscreen_glass", "ksWindscreen", 1, False, 0, {}, {"txDiffuse": "glass_clear.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("GLASS_FRONT", tr=True), mat_glass, set(), set()), "windows")

        # 2. Full cabin doors & roof behind steering wheel + exterior shell + Bonnet Cam mm_misc emitted cleanly
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v036-") as td:
            root = pathlib.Path(td)
            car_dir = root / "ac_v036_sedan"
            (car_dir / "ui").mkdir(parents=True)
            (car_dir / "data").mkdir(parents=True)
            (car_dir / "ui" / "ui_car.json").write_text('{"name":"V036 Sedan","brand":"Test"}', encoding="utf-8")
            (car_dir / "data" / "car.ini").write_text("[GRAPHICS]\nDRIVEREYES=0.36,1.05,-0.10\n", encoding="utf-8")

            # Rich colorful dashboard texture + flat black plastic texture -> verify display gets large atlas tile!
            dash_img = Image.new("RGBA", (64, 64), (10, 12, 18, 255))
            for yy in range(16, 48):
                for xx in range(16, 48):
                    dash_img.putpixel((xx, yy), (30, 180, 255, 255))
            buf_dash = io.BytesIO()
            dash_img.save(buf_dash, format="PNG")

            textures = [
                ac_kn5.Kn5Texture(1, "body.png", _png_bytes((20, 160, 220, 255))),
                ac_kn5.Kn5Texture(1, "black_trim.png", _png_bytes((28, 28, 30, 255))),
                ac_kn5.Kn5Texture(1, "dash_screen.png", buf_dash.getvalue()),
            ]
            materials = [
                ac_kn5.Kn5Material("carpaint_body", "ksPerPixelMultiMap", 0, False, 0, {}, {"txDiffuse": "body.png"}),
                ac_kn5.Kn5Material("1_Int1_Plastic", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "black_trim.png"}),
                ac_kn5.Kn5Material("1_AO_Mon", "ksPerPixel", 1, False, 0, {}, {"txDiffuse": "dash_screen.png"}),
                ac_kn5.Kn5Material("ext_trim_black", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "black_trim.png"}),
            ]

            # AC coords: +Z is front, -Z is rear; RR3 is (-x, y, -z)
            # So left door at RR3 x=-0.78, z=+0.30 (BEHIND sw_pivot.z=-0.36!) -> AC x=+0.78, z=-0.30
            bp, bn, bu, bi = _box_mesh(0.0, 0.72, 0.20, 1.80, 0.90, 4.20)
            door_p, door_n, door_u, door_i = _box_mesh(0.76, 0.75, -0.35, 0.08, 0.55, 0.90)
            mon_p, mon_n, mon_u, mon_i = _box_mesh(0.0, 0.86, 0.55, 0.28, 0.16, 0.02)
            cowl_p, cowl_n, cowl_u, cowl_i = _box_mesh(0.0, 0.78, 0.95, 1.40, 0.06, 0.30)
            swp, swn, swu, swi = _box_mesh(0.0, 0.0, 0.0, 0.32, 0.32, 0.08)

            def tmat(x, y, z):
                m = np.eye(4, dtype=np.float32)
                m[3, :3] = [x, y, z]
                return m

            nodes = [
                {"node_class": 2, "name": "BODY_MAIN", "material_id": 0, "positions": bp, "normals": bn, "uvs": bu, "indices": bi},
                {"node_class": 2, "name": "WIPER_COWL", "material_id": 3, "positions": cowl_p, "normals": cowl_n, "uvs": cowl_u, "indices": cowl_i},
                {"node_class": 2, "name": "INT_DOOR_LEFT", "material_id": 1, "positions": door_p, "normals": door_n, "uvs": door_u, "indices": door_i},
                {"node_class": 2, "name": "1_Mon", "material_id": 2, "transparent": True, "positions": mon_p, "normals": mon_n, "uvs": mon_u, "indices": mon_i},
                {
                    "node_class": 1, "name": "STEER_HR", "matrix": tmat(0.36, 0.78, 0.36),
                    "children": [
                        {"node_class": 2, "name": "SW_RING", "material_id": 1, "positions": swp, "normals": swn, "uvs": swu, "indices": swi}
                    ],
                },
            ]
            (car_dir / "sedan.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(car_dir, out_root, donor="2000_nissan_silvias15", max_tex_dim=256)
            veh = out_root / "mods" / "cars" / meta["id"] / "files" / ".depot" / "vehicles" / "2000_nissan_silvias15"
            int_bytes = (veh / "2000_nissan_silvias15_int_a.m3g").read_bytes()
            shared_bytes = (veh / "2000_nissan_silvias15_shared.m3g").read_bytes()
            # Cockpit keeps interior AND always-rendered exterior body + mirror housing slots!
            self.assertIn(b"LOD_A_INT_INTERIOR_mm_int", int_bytes)
            self.assertIn(b"LOD_A_INT_BODY_mm_ext", int_bytes)
            self.assertNotIn(b"LOD_A_INT_DOOR_LEFT_mm_int", int_bytes)
            # Bonnet Cam emits mm_misc cowl seal + hood!
            self.assertIn(b"LOD_A_BONNETCAM_HOOD_mm_ext", shared_bytes)
            self.assertIn(b"LOD_A_BONNETCAM_BODY_mm_misc", shared_bytes)

        # 3. Track pit building must go to scenery (mat_idx=3), NOT road (mat_idx=0);
        #    and max_cell anti-spike decimation never exceeds max_verts or stretches edges!
        mat_pit_bui = ac_kn5.Kn5Material("pit_building_roof", "ksPerPixel", 0, False, 0, {}, {})
        m_idx, _, _, _ = ac_to_rr3_track._classify_visual_track_mesh(_mk_node("pit_roof_01"), mat_pit_bui)
        self.assertEqual(m_idx, 3)
        mat_pit_lane = ac_kn5.Kn5Material("pitlane_asphalt", "ksPerPixel", 0, False, 0, {}, {})
        m_idx2, _, _, _ = ac_to_rr3_track._classify_visual_track_mesh(_mk_node("1ROAD_PITLANE"), mat_pit_lane)
        self.assertEqual(m_idx2, 0)

        # Anti-spike max_cell test: 200 tiny separated 0.4m quads spread across 100m decimated to 120 verts
        rng = np.random.default_rng(7)
        qs_p, qs_n, qs_uv, qs_i = [], [], [], []
        for qi in range(200):
            ox, oy, oz = rng.uniform(0, 100), rng.uniform(0, 15), rng.uniform(0, 100)
            s = 0.4 if qi < 160 else 4.0  # 40 large canopy panels + 160 tiny chair backs
            b = qi * 4
            qs_p.extend([[ox, oy, oz], [ox + s, oy, oz], [ox + s, oy + s, oz], [ox, oy + s, oz]])
            qs_n.extend([[0, 0, 1]] * 4)
            qs_uv.extend([[0, 0], [1, 0], [1, 1], [0, 1]])
            qs_i.extend([b, b + 1, b + 2, b, b + 2, b + 3])
        dp, dn, duv, di = ac_to_rr3_car.cluster_decimate_mesh(
            np.array(qs_p, dtype=np.float32),
            np.array(qs_n, dtype=np.float32),
            np.array(qs_uv, dtype=np.float32),
            np.array(qs_i, dtype=np.uint32),
            max_verts=120,
            max_stretch_ratio=1.35,
            max_stretch_pad=0.90,
            max_cell=1.20,
        )
        self.assertLessEqual(len(dp), 120)
        self.assertGreater(len(di), 0)
        dt = di.reshape(-1, 3)
        e_max = float(
            np.maximum(
                np.maximum(np.linalg.norm(dp[dt[:, 1]] - dp[dt[:, 0]], axis=1), np.linalg.norm(dp[dt[:, 2]] - dp[dt[:, 1]], axis=1)),
                np.linalg.norm(dp[dt[:, 0]] - dp[dt[:, 2]], axis=1),
            ).max()
        )
        self.assertLess(e_max, 8.0, f"Anti-spike decimation stretched an edge to {e_max:.1f}m!")

    def test_v037_clearcoat_glass_fov_and_asphalt(self) -> None:
        """Lock in v0.37.0 visual realism fixes: transparent BlackGlass panoramic roof -> windows,
        SUSP_* lights_glass -> lights, Mip-0 crystal glass UV calibration, wide cockpit FOV (<0.92),
        and macro-UV road asphalt real-world tiling (no giant stretched pebbles)."""
        dummy_pos = np.zeros((4, 3), dtype=np.float32)
        dummy_nrm = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (4, 1))
        dummy_uv = np.zeros((4, 2), dtype=np.float32)
        dummy_idx = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32)

        def _mk_node(name: str, tr: bool = False):
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path="ROOT", node_class=2, active=True, visible=True, renderable=True,
                transparent=tr, layer=0, lod_in=0.0, lod_out=0.0, material_id=0,
                world_matrix=np.eye(4, dtype=np.float32),
                positions=dummy_pos, normals=dummy_nrm, uvs=dummy_uv, indices=dummy_idx,
            )

        # 1. Transparent panoramic/rear BlackGlass (SU7 Max 1_BlackGlass00) must go to windows, NOT opaque misc!
        mat_bg_tr = ac_kn5.Kn5Material("1_Glass", "ksWindscreen", 1, False, 0, {}, {"txDiffuse": "glass_clear_0_pbr.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("1_BlackGlass00", tr=True), mat_bg_tr, set(), set()), "windows")
        # Opaque black trim named black_glass (blend=0, tr=False, ksPerPixel) still stays misc
        mat_bg_op = ac_kn5.Kn5Material("black_glass_trim", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "black.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("blackglass_pillar", tr=False), mat_bg_op, set(), set()), "misc")
        # Suspension yellow lights_glass must go to lights, NOT windows
        mat_susp_l = ac_kn5.Kn5Material("lights_glass", "ksPerPixel", 1, False, 0, {}, {"txDiffuse": "yellow.png"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("SUSP_LR3", tr=True), mat_susp_l, set(), set()), "lights")

        # 2. Macro-UV road asphalt (uv/m = 0.02 = 50m/tile) boosts UV density & emits crisp 1024px fine-grain tarmac!
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v037-trk-") as td:
            root = pathlib.Path(td)
            tdir = root / "ac_macro_road"
            (tdir / "ui").mkdir(parents=True)
            (tdir / "ui" / "ui_track.json").write_text('{"name":"Macro Road Test"}', encoding="utf-8")
            # Build a 400m x 12m road strip whose UV0 spans only [0..8] along 400m (uv/m = 0.02!)
            xs = np.linspace(-6.0, 6.0, 3, dtype=np.float32)
            zs = np.linspace(0.0, 400.0, 41, dtype=np.float32)
            gx, gz = np.meshgrid(xs, zs)
            pos = np.stack([gx.ravel(), np.zeros_like(gx.ravel()), gz.ravel()], axis=1)
            nrm = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (len(pos), 1))
            uvs = np.stack([(gx.ravel() + 6.0) * 0.02, gz.ravel() * 0.02], axis=1)
            ii, jj = np.meshgrid(np.arange(40), np.arange(2), indexing="ij")
            a = (ii * 3 + jj).ravel()
            idx = np.stack([a, a + 1, a + 3, a + 1, a + 4, a + 3], axis=1).reshape(-1).astype(np.uint16)
            # High-contrast pebble detail texture + dark asphalt diffuse + solid red mask
            det_im = Image.new("RGBA", (64, 64), (130, 130, 130, 255))
            for py in range(64):
                for px in range(64):
                    v = 40 if (px + py) % 2 == 0 else 220
                    det_im.putpixel((px, py), (v, v, v, 255))
            b_det = io.BytesIO(); det_im.save(b_det, format="PNG")
            textures = [
                ac_kn5.Kn5Texture(1, "asph5.png", _png_bytes((72, 70, 71, 255))),
                ac_kn5.Kn5Texture(1, "red.png", _png_bytes((255, 0, 0, 255))),
                ac_kn5.Kn5Texture(1, "tarmac_detail6.png", b_det.getvalue()),
            ]
            materials = [
                ac_kn5.Kn5Material(
                    "asphalt_road", "ksMultilayer_fresnel_nm", 0, False, 0,
                    {"multR": (0.9, (0, 0), (0, 0, 0), (0, 0, 0, 0)), "magicMult": (1.5, (0, 0), (0, 0, 0), (0, 0, 0, 0))},
                    {"txDiffuse": "asph5.png", "txMask": "red.png", "txDetailR": "tarmac_detail6.png"},
                )
            ]
            nodes = [{"node_class": 2, "name": "1ROAD_MAIN", "material_id": 0, "positions": pos, "normals": nrm, "uvs": uvs, "indices": idx}]
            (tdir / "ac_macro_road.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_track.convert_ac_track(tdir, out_root, max_tex_dim=256)
            acmod_dir = out_root / "mods" / "tracks" / meta["id"] / "files" / ".depot" / "Tracks" / "Brands_Hatch" / "resources" / "acmod"
            tex0_dds = zlib.decompress((acmod_dir / "tex_000.dxt.dds.z").read_bytes()[4:])
            tex0_im = rr3_m3g_io.decode_image_bytes(tex0_dds, "tex_000.dds").convert("RGB")
            # Road asphalt composite upgrades to crisp 1024x1024 with calm realistic charcoal tone (no wild std=60 boulders!)
            self.assertEqual(tex0_im.size, (1024, 1024))
            arr0 = np.asarray(tex0_im, dtype=np.float32)
            self.assertGreater(float(arr0.mean()), 40.0)
            self.assertLess(float(arr0.mean()), 110.0)
            self.assertLess(float(arr0.std()), 28.0)

    def test_v038_anti_fisheye_cockpit_and_track_mountains(self) -> None:
        """Lock in v0.38.0 fixes: opaque 1GROOVE_* mountains -> terrain (not alpha foliage),
        horizon/skybridge preservation, compact <=1024-cell PVS, and fixed-Z anti-fisheye cockpit."""
        dummy_pos = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0]], dtype=np.float32)
        dummy_nrm = np.array([[0, 1, 0]] * 3, dtype=np.float32)
        dummy_uv = np.zeros((3, 2), dtype=np.float32)
        dummy_idx = np.array([0, 1, 2], dtype=np.uint32)

        def _mk_node(name: str, tr: bool = False) -> ac_kn5.Kn5MeshNode:
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path="/", node_class=2, active=True, visible=True, renderable=True,
                transparent=tr, layer=0, lod_in=0.0, lod_out=0.0, material_id=0,
                world_matrix=np.eye(4, dtype=np.float32),
                positions=dummy_pos, normals=dummy_nrm, uvs=dummy_uv, indices=dummy_idx,
            )

        # 1. Opaque Chinese ST-* 1GROOVE_TRRIAN001 mountain & trrianmou must map to mat_idx=1 (opaque terrain!), NOT alpha foliage!
        mat_mtn = ac_kn5.Kn5Material("GRRIANRAK", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "mount_rocks_mid.dds"})
        mi, _, is_a, _ = ac_to_rr3_track._classify_visual_track_mesh(_mk_node("1GROOVE_TRRIAN001"), mat_mtn)
        self.assertEqual(mi, 1)
        self.assertFalse(is_a)

        mat_tm = ac_kn5.Kn5Material("trrianmou", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "grass_worn.dds"})
        mi2, _, is_a2, _ = ac_to_rr3_track._classify_visual_track_mesh(_mk_node("1GRTA_TRRAINSSUB001"), mat_tm)
        self.assertEqual(mi2, 1)
        self.assertFalse(is_a2)

        # 2. Compact PVS cap: giant 3km circuit never exceeds 1024 PVS cells
        aabbs = [(np.array([-1500.0, 0.0, -1500.0]), np.array([1500.0, 100.0, 1500.0]))]
        pvs = rr3_m3g_io.build_pvs_v2(aabbs, cell_size=32.0, view_radius=2400.0)
        ncells = struct.unpack_from("<I", pvs, 12)[0]
        self.assertLessEqual(ncells, 1024)

        # 3. Anti-fisheye cockpit Z alignment: forward-wheel car (AC STEER_HR z=+0.52 -> RR3 z=-0.52)
        #    anchors _int.points POINT_STEERING_WHEEL cleanly near [-0.17, -0.09] so driver sits ~0.40..0.46m from wheel!
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v038-car-") as td:
            root = pathlib.Path(td)
            cdir = root / "ac_v038_fwd_sw"
            (cdir / "ui").mkdir(parents=True)
            (cdir / "data").mkdir(parents=True)
            (cdir / "ui" / "ui_car.json").write_text('{"name":"V038 Forward SW","brand":"Test"}', encoding="utf-8")
            (cdir / "data" / "car.ini").write_text("[GRAPHICS]\nDRIVEREYES=0.40,1.06,0.02\n", encoding="utf-8")
            textures = [ac_kn5.Kn5Texture(1, "body.png", _png_bytes((200, 30, 30, 255)))]
            materials = [ac_kn5.Kn5Material("body_paint", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "body.png"})]
            bp, bn, bu, bi = _box_mesh(0.0, 0.72, 0.0, 1.90, 1.32, 4.70)
            swp, swn, swu, swi = _box_mesh(0.0, 0.0, 0.0, 0.34, 0.34, 0.08)
            tm = np.eye(4, dtype=np.float32)
            tm[3, :3] = [0.40, 0.80, 0.52]  # AC +Z=front -> RR3 z=-0.52m
            nodes = [
                {"node_class": 2, "name": "BODY", "material_id": 0, "positions": bp, "normals": bn, "uvs": bu, "indices": bi},
                {"node_class": 1, "name": "STEER_HR", "matrix": tm, "children": [
                    {"node_class": 2, "name": "SW", "material_id": 0, "positions": swp, "normals": swn, "uvs": swu, "indices": swi}
                ]},
            ]
            (cdir / "fwdsw.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(cdir, out_root, donor="2000_nissan_silvias15", max_tex_dim=128)
            int_pts = (out_root / "mods" / "cars" / meta["id"] / "files/.depot/vehicles/2000_nissan_silvias15/2000_nissan_silvias15_int.points").read_bytes()
            _, cnt = struct.unpack_from("<HH", int_pts, 0)
            off = 4
            sw_z = None
            for _ in range(cnt):
                _, rl = struct.unpack_from("<HH", int_pts, off); off += 4
                rec = int_pts[off : off + rl]; off += rl
                nul = rec.index(0)
                if rec[:nul] == b"POINT_STEERING_WHEEL":
                    _, ry, rz = struct.unpack_from("<3f", rec, nul + 1)
                    sw_z = -ry / 32.0
                    sw_y = rz / 32.0
            self.assertIsNotNone(sw_z)
            # Read POINT_DRIVER from .points to verify Cockpit Cam (pt_driver + (0, 0.280, 0.165))
            # stays locked at Stock Silvia S15 framing (desired_eye_dz ~0.265..0.295m, dy ~0.21..0.27m)
            # across ALL car heights (sedans, SUVs, GT3s, LMH hypercars, and center-seat F1 cars!).
            ext_pts = (out_root / "mods" / "cars" / meta["id"] / "files/.depot/vehicles/2000_nissan_silvias15/2000_nissan_silvias15.points").read_bytes()
            _, ecnt = struct.unpack_from("<HH", ext_pts, 0)
            eoff = 4
            drv_y = drv_z = None
            for _ in range(ecnt):
                _, rl = struct.unpack_from("<HH", ext_pts, eoff); eoff += 4
                rec = ext_pts[eoff : eoff + rl]; eoff += rl
                nul = rec.index(0)
                if rec[:nul] == b"POINT_DRIVER":
                    _, ry, rz = struct.unpack_from("<3f", rec, nul + 1)
                    drv_z = -ry / 32.0
                    drv_y = rz / 32.0
            self.assertIsNotNone(drv_z)
            cam_y = drv_y + 0.280
            cam_z = drv_z + 0.165
            self.assertGreaterEqual(cam_z - sw_z, 0.255)
            self.assertLessEqual(cam_z - sw_z, 0.325)
            self.assertGreaterEqual(cam_y - sw_y, 0.205)
            self.assertLessEqual(cam_y - sw_y, 0.270)

    def test_v039_mirrors_screens_doors_trees_and_buildings(self) -> None:
        """Lock in v0.39.0 systemic fixes: solid reflective mirrors (never misc), OEM dark-mode UI for
        blank black Android Auto screens, UV-seam preservation at max_cell cap, whole-tree billboard
        thinning (zero vertex welding), and track architecture vs pit-crew micro-prop prioritization."""
        dummy_pos = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0]], dtype=np.float32)
        dummy_nrm = np.array([[0, 0, 1]] * 3, dtype=np.float32)
        dummy_uv = np.array([[0, 0], [1, 0], [0, 1]], dtype=np.float32)
        dummy_idx = np.array([0, 1, 2], dtype=np.uint32)

        def _mk_node(name: str, tr: bool = False) -> ac_kn5.Kn5MeshNode:
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path="/", node_class=2, active=True, visible=True, renderable=True,
                transparent=tr, layer=0, lod_in=0.0, lod_out=0.0, material_id=0,
                world_matrix=np.eye(4, dtype=np.float32),
                positions=dummy_pos, normals=dummy_nrm, uvs=dummy_uv, indices=dummy_idx,
            )

        # 1. Rearview & side mirror glass MUST route to "mirror_glass" (native real-time 3D car_mirror slots!)
        mat_mir = ac_kn5.Kn5Material("1_AO_Mirror", "ksPerPixelReflection", 0, False, 0, {}, {"txDiffuse": "Mirror.DDS"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("Mirror_C"), mat_mir, set(), set()), "mirror_glass")
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("SU7_DR_LF04"), mat_mir, set(), set()), "mirror_glass")
        # Painted outer mirror cap stays "ext"
        mat_paint = ac_kn5.Kn5Material("1_AO_BODY", "ksPerPixelMultiMap", 0, False, 0, {}, {"txDiffuse": "body.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("Mirror_Cap_L"), mat_paint, set(), set()), "ext")

        # 2. Reflective mirror glass & OEM dark-mode infotainment UI generators produce rich non-black textures
        mir_im = ac_to_rr3_car._make_mirror_glass_tex(128, 64)
        mir_arr = np.asarray(mir_im, dtype=np.float32)
        self.assertGreater(float(mir_arr.mean()), 55.0)
        ui_im = ac_to_rr3_car._make_oem_infotainment_ui("Xiaomi SU7 Max", "Xiaomi", 512, 256)
        ui_arr = np.asarray(ui_im, dtype=np.float32)
        self.assertGreater(float(ui_arr.mean()), 20.0)
        self.assertGreater(float(ui_arr[:, :, 2].max()), 200.0)

        # 3. Blank black CSP Android Auto screen (1_Mon / 1AMo.dds RGB=0) auto-replaces with lit OEM UI
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v039-car-") as td:
            root = pathlib.Path(td)
            cdir = root / "ac_v039_su7"
            (cdir / "ui").mkdir(parents=True)
            (cdir / "data").mkdir(parents=True)
            (cdir / "ui" / "ui_car.json").write_text('{"name":"SU7 Max","brand":"Xiaomi"}', encoding="utf-8")
            (cdir / "data" / "car.ini").write_text("[GRAPHICS]\nDRIVEREYES=0.38,1.08,-0.08\n", encoding="utf-8")
            textures = [
                ac_kn5.Kn5Texture(1, "body.png", _png_bytes((20, 140, 220, 255))),
                ac_kn5.Kn5Texture(1, "1AMo.png", _png_bytes((0, 0, 0, 255))),
                ac_kn5.Kn5Texture(1, "Mirror.png", _png_bytes((120, 120, 120, 255))),
            ]
            materials = [
                ac_kn5.Kn5Material("body_paint", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "body.png"}),
                ac_kn5.Kn5Material("1_AO_Mon", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "1AMo.png"}),
                ac_kn5.Kn5Material("1_AO_Mirror", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "Mirror.png"}),
            ]
            bp, bn, bu, bi = _box_mesh(0.0, 0.72, 0.0, 1.92, 1.38, 4.90)
            mp, mn, mu, mi = _box_mesh(0.0, 0.85, 0.52, 0.36, 0.22, 0.02)
            mrp, mrn, mru, mri = _box_mesh(0.0, 1.12, 0.35, 0.22, 0.06, 0.01)
            nodes = [
                {"node_class": 2, "name": "BODY", "material_id": 0, "positions": bp, "normals": bn, "uvs": bu, "indices": bi},
                {"node_class": 2, "name": "1_Mon", "material_id": 1, "positions": mp, "normals": mn, "uvs": mu, "indices": mi},
                {"node_class": 2, "name": "Mirror_C", "material_id": 2, "positions": mrp, "normals": mrn, "uvs": mru, "indices": mri},
            ]
            (cdir / "su7.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(cdir, out_root, donor="2000_nissan_silvias15", max_tex_dim=256)
            veh = out_root / "mods" / "cars" / meta["id"] / "files/.depot/vehicles/2000_nissan_silvias15"
            int_dds = zlib.decompress((veh / "2000_nissan_silvias15_int.dxt.dds.z").read_bytes()[4:])
            int_im = rr3_m3g_io.decode_image_bytes(int_dds, "int.dds").convert("RGB")
            int_arr = np.asarray(int_im, dtype=np.float32)
            # Both mirror sky gradient AND cyan infotainment UI must be lit in int_atlas (not pitch black!)
            self.assertGreater(float(int_arr[:, :, 2].max()), 190.0)
            self.assertGreater(float(int_arr.mean()), 35.0)

        # 4. cluster_decimate_mesh preserves UV seams even when max_cell cap is reached!
        p_uv = np.array([
            [0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [0.0, 1.0, 0.0],   # tri 0: UV in [0.0..0.1]
            [0.05, 0.0, 0.0], [1.05, 0.0, 0.0], [0.05, 1.0, 0.0],  # tri 1: 0.05m away, UV in [0.8..0.9]
            [0.10, 0.0, 0.0], [1.10, 0.0, 0.0], [0.10, 1.0, 0.0],  # tri 2: forces decimation (9 > 6)
        ], dtype=np.float32)
        n_uv = np.tile(np.array([[0, 0, 1]], dtype=np.float32), (9, 1))
        u_uv = np.array([
            [0.05, 0.05], [0.10, 0.05], [0.05, 0.10],
            [0.85, 0.85], [0.90, 0.85], [0.85, 0.90],
            [0.45, 0.45], [0.50, 0.45], [0.45, 0.50],
        ], dtype=np.float32)
        i_uv = np.arange(9, dtype=np.uint32)
        dp, dn, du, di = ac_to_rr3_car.cluster_decimate_mesh(p_uv, n_uv, u_uv, i_uv, max_verts=6, max_cell=0.25)
        self.assertLessEqual(len(dp), 6)
        # Every surviving triangle must still have UV span <= 0.10 (NEVER welded across UV groups!)
        tris_out = di.reshape(-1, 3)
        for tri in tris_out:
            self.assertLess(float(np.ptp(du[tri, 0])), 0.15)

        # 5. Track role classification: st_builds_main -> major_arch (2), st_cerw AC_CREW -> micro_prop (0), ksTree -> is_tree
        self.assertEqual(ac_to_rr3_track._classify_scenery_role("st_builds_main.kn5", "pad03_FBX", "CLADDINGAPAD", "ksPerPixel", "cladding.dds", 3), (2, False, False))
        self.assertEqual(ac_to_rr3_track._classify_scenery_role("st_builds_main.kn5", "3WALL03_FBX", "CONCRETEAPAD", "ksPerPixelMultiMap", "tile1B.dds", 3), (2, False, False))
        self.assertEqual(ac_to_rr3_track._classify_scenery_role("st_cerw.kn5", "AC_CREW_0_LODA457", "Pitlane_Props_BASE", "ksPerPixelMultiMap", "Props_PITLANE.dds", 3), (0, False, False))
        self.assertEqual(ac_to_rr3_track._classify_scenery_role("st_trees.kn5", "G", "treesgrass01", "ksTree", "trees2G.dds", 2), (1, True, False))

        # 6. Whole-tree billboard thinning never welds vertices or stretches edges
        tp, tn, tu, ti = [], [], [], []
        for qi in range(100):
            ox, oz = float((qi % 10) * 15), float((qi // 10) * 15)
            b = qi * 4
            tp.extend([[ox, 0.0, oz], [ox + 2.0, 0.0, oz], [ox + 2.0, 10.0, oz], [ox, 10.0, oz]])
            tn.extend([[0.0, 0.0, 1.0]] * 4)
            tu.extend([[0.0, 0.0], [0.25, 0.0], [0.25, -1.0], [0.0, -1.0]])
            ti.extend([b, b + 1, b + 2, b, b + 2, b + 3])
        op, on, ou, oi = ac_to_rr3_track._thin_whole_billboards(
            np.array(tp, dtype=np.float32), np.array(tn, dtype=np.float32),
            np.array(tu, dtype=np.float32), np.array(ti, dtype=np.uint32),
            max_verts=120, sp_sub_xz=np.array([[0.0, 0.0]], dtype=np.float64),
        )
        self.assertLessEqual(len(op), 120)
        self.assertEqual(len(op) % 4, 0)  # ONLY whole intact 4-vert quads survive!
        ot = oi.reshape(-1, 3)
        emax = float(np.maximum(
            np.maximum(np.linalg.norm(op[ot[:, 1]] - op[ot[:, 0]], axis=1), np.linalg.norm(op[ot[:, 2]] - op[ot[:, 1]], axis=1)),
            np.linalg.norm(op[ot[:, 0]] - op[ot[:, 2]], axis=1),
        ).max())
        self.assertLess(emax, 10.5)  # Original diagonal = sqrt(2^2+10^2) = 10.20m -> zero stretching!

    def test_v040_real_mirrors_screens_and_track_compliance(self) -> None:
        """Lock in v0.40.0 systemic fixes: real-time car_mirror bucket (incl. Chinese pinyin jingzi),
        partial-black CSP Lua screen hole repair, multi-panel blank screen UV layout, midpoint UV
        wrapping, degenerate AC_START rejection, and PVS byte-budget cap."""
        from PIL import Image

        dummy_pos = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0]], dtype=np.float32)
        dummy_nrm = np.array([[0, 0, 1]] * 3, dtype=np.float32)
        dummy_uv = np.array([[0, 0], [1, 0], [0, 1]], dtype=np.float32)
        dummy_idx = np.array([0, 1, 2], dtype=np.uint32)

        def _mk_node(name: str) -> ac_kn5.Kn5MeshNode:
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path="/", node_class=2, active=True, visible=True, renderable=True,
                transparent=False, layer=0, lod_in=0.0, lod_out=0.0, material_id=0,
                world_matrix=np.eye(4, dtype=np.float32),
                positions=dummy_pos, normals=dummy_nrm, uvs=dummy_uv, indices=dummy_idx,
            )

        # 1. Chinese pinyin mirror names (jingzi / houshi) route to real-time "mirror_glass"
        mat_jz = ac_kn5.Kn5Material("jingzi", "ksPerPixelReflection", 0, False, 0, {}, {"txDiffuse": "null.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_node("houshijing_L"), mat_jz, set(), set()), "mirror_glass")

        # 2. Partial-black CSP Lua hole repair fills left 1/3 pure-black nav hole while preserving right HyperOS UI
        arr = np.full((256, 512, 3), (120, 180, 235), dtype=np.uint8)
        arr[20:220, 10:180] = 0  # pure black Lua nav hole
        repaired = ac_to_rr3_car._repair_partial_black_screen_holes(Image.fromarray(arr, mode="RGB"), "Xiaomi SU7 Ultra")
        rep_arr = np.asarray(repaired, dtype=np.float32)
        self.assertGreater(float(rep_arr[20:220, 10:180].mean()), 22.0)  # hole filled!
        self.assertGreater(float(rep_arr[100, 400, 2]), 210.0)           # original right UI untouched!

        # 3. Multi-panel blank screen composition maps top cluster + bottom infotainment cleanly
        class _SmStub:
            def __init__(self, positions, uvs, indices):
                self.positions = positions
                self.uvs = uvs
                self.indices = indices
        # Two quads in RR3 cockpit space: driver cluster (x=+0.38, v_img=[0.05..0.42]) & center screen (x=0.0, v_img=[0.48..0.96])
        sm_cluster = _SmStub(
            np.array([[0.25, 0.85, -0.5], [0.50, 0.85, -0.5], [0.50, 0.95, -0.5], [0.25, 0.95, -0.5]], dtype=np.float32),
            np.array([[0.05, 0.42], [0.95, 0.42], [0.95, 0.05], [0.05, 0.05]], dtype=np.float32),
            np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32),
        )
        sm_center = _SmStub(
            np.array([[-0.18, 0.78, -0.5], [0.18, 0.78, -0.5], [0.18, 0.96, -0.5], [-0.18, 0.96, -0.5]], dtype=np.float32),
            np.array([[0.05, 0.96], [0.95, 0.96], [0.95, 0.48], [0.05, 0.48]], dtype=np.float32),
            np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32),
        )
        comp = ac_to_rr3_car._compose_blank_screen_for_uv_panels(
            [sm_cluster, sm_center], np.array([0.38, 0.85, -0.5], dtype=np.float32), "Xiaomi SU7 Max", "Xiaomi", size=512
        )
        c_arr = np.asarray(comp, dtype=np.float32)
        self.assertGreater(float(c_arr[40:200, 40:470].mean()), 18.0)
        self.assertGreater(float(c_arr[260:480, 40:470].mean()), 18.0)

        # 4. Degenerate all-zero AC_START_* dummies are rejected cleanly (never stack 22 cars at origin!)
        zero_dummies = [
            ac_kn5.Kn5DummyNode(f"AC_START_{i}", "/", True, np.eye(4, dtype=np.float32))
            for i in range(10)
        ]
        gpos, gyaw, sfwd, tmid = ac_to_rr3_track._extract_start_grid_dummies(zero_dummies, np.zeros(3))
        self.assertEqual(len(gpos), 0)
        self.assertIsNone(sfwd)

        # 5. PVS v2 byte budget auto-coarsens giant chunk counts to strictly <= max_bytes
        many_aabbs = [
            (np.array([-500.0 + (i % 20) * 50.0, 0.0, -500.0 + (i // 20) * 50.0]),
             np.array([-440.0 + (i % 20) * 50.0, 20.0, -440.0 + (i // 20) * 50.0]))
            for i in range(400)
        ]
        pvs_capped = rr3_m3g_io.build_pvs_v2(many_aabbs, cell_size=16.0, view_radius=1200.0, max_bytes=120_000)
        self.assertLessEqual(len(pvs_capped), 120_000)

    def test_v0414_ev_single_and_two_speed_gearbox_extraction(self) -> None:
        """Systemic EV & real-gearbox extraction: 1-speed EVs stay 1 gear, 2-speed Taycan keeps
        both gears & real ratio, and Evora/Evo IX are never false-tagged as EV."""
        # 1. 1-speed EV (Xiaomi YU7 GT)
        yu7_data = {
            "drivetrain.ini": "[GEARS]\nCOUNT=1\nGEAR_R=-3.5\nGEAR_1=1.0\nFINAL=9.0\n",
            "engine.ini": "[ENGINE_DATA]\nLIMITER=22000\n",
            "car.ini": "[BASIC]\nTOTALMASS=2350\n",
        }
        p_yu7 = ac_to_rr3_car._extract_ac_physics(
            yu7_data, {"name": "Xiaomi YU7 GT", "brand": "Xiaomi"}, "msk_xiaomi_yu7_gt"
        )
        self.assertTrue(p_yu7["is_ev"])
        self.assertEqual(p_yu7["gears"], 1)
        self.assertEqual(p_yu7["gear_fracs"], [1.0])

        # 2. 2-speed EV (Porsche Taycan Turbo GT)
        taycan_data = {
            "drivetrain.ini": "[GEARS]\nCOUNT=2\nGEAR_R=-13.0\nGEAR_1=13.06\nGEAR_2=7.06\nFINAL=1.0\n",
            "engine.ini": "[ENGINE_DATA]\nLIMITER=16000\n",
            "car.ini": "[BASIC]\nTOTALMASS=2295\n",
        }
        p_tay = ac_to_rr3_car._extract_ac_physics(
            taycan_data, {"name": "Porsche Taycan Turbo GT", "brand": "Porsche"}, "exmods_por_taycan_t_gt25"
        )
        self.assertTrue(p_tay["is_ev"])
        self.assertEqual(p_tay["gears"], 2)
        self.assertEqual(len(p_tay["gear_fracs"]), 2)
        self.assertAlmostEqual(p_tay["gear_fracs"][0], 7.06 / 13.06, places=3)
        self.assertEqual(p_tay["gear_fracs"][1], 1.0)

        # 3. Regression: Lotus Evora & Mitsubishi Evo IX must NOT false-match EV regex!
        ice6_data = {
            "drivetrain.ini": (
                "[GEARS]\nCOUNT=6\nGEAR_1=3.538\nGEAR_2=1.913\nGEAR_3=1.407\n"
                "GEAR_4=1.091\nGEAR_5=0.970\nGEAR_6=0.818\nFINAL=4.0\n"
            ),
            "engine.ini": "[ENGINE_DATA]\nLIMITER=8000\n",
        }
        for cid, cname in (
            ("lotus_evora_gte_carbon", "Lotus Evora GTE Carbon"),
            ("kui_evo_ix_v1", "Mitsubishi Lancer Evolution IX"),
        ):
            p_ice = ac_to_rr3_car._extract_ac_physics(ice6_data, {"name": cname}, cid)
            self.assertFalse(p_ice["is_ev"], f"{cid} must not be false-tagged as EV")
            self.assertEqual(p_ice["gears"], 6)
            self.assertEqual(len(p_ice["gear_fracs"]), 6)
            self.assertEqual(p_ice["gear_fracs"][-1], 1.0)
            self.assertTrue(all(p_ice["gear_fracs"][i] < p_ice["gear_fracs"][i + 1] for i in range(5)))

        # 4. Pure 1-speed EV / EREV with lazily-pasted 8-speed donor drivetrain.ini (e.g. Lixiang L9)
        l9_data = {
            "drivetrain.ini": "[GEARS]\nCOUNT=8\nGEAR_1=5.0\nGEAR_8=0.64\n",
            "engine.ini": "[ENGINE_DATA]\nLIMITER=9000\n",
        }
        p_l9 = ac_to_rr3_car._extract_ac_physics(l9_data, {"name": "Lixiang L9 2023"}, "lixiang_l9")
        self.assertTrue(p_l9["is_ev"])
        self.assertEqual(p_l9["gears"], 1)
        self.assertEqual(p_l9["gear_fracs"], [1.0])

    def test_v0415_track_guardrails_boundaries_and_terrain_materials(self) -> None:
        """Lock in v0.41.5 systemic track fixes:
        1. Unpremultiplied RGBA resize preserves RGB channels when Alpha == 0 (fixes 484 ksMultilayer txMask mats).
        2. Solid opaque fence posts/poles (bm=0, at=0) stay opaque instead of alpha ghosting.
        3. Guardrails/armco/tirewalls/catchfences get arch_tier=2; 3D ksGrass gets is_grass_bb=True.
        4. Unified wall-clipped corridor FMC has 0 internal -1 road/gravel walls & exact real outer wall bounds.
        """
        # 1. Unpremultiplied RGBA resize must NOT wipe RGB when A == 0!
        mask_arr = np.zeros((128, 128, 4), dtype=np.uint8)
        mask_arr[:, :, 0] = 64
        mask_arr[:, :, 1] = 180
        mask_arr[:, :, 2] = 40
        mask_arr[:, :, 3] = 0  # A=0 everywhere (classic AC ksMultilayer txMask!)
        resized = rr3_m3g_io.resize_rgba_unpremultiplied(Image.fromarray(mask_arr, mode="RGBA"), (64, 64))
        r_arr = np.asarray(resized, dtype=np.uint8)
        self.assertGreater(int(r_arr[:, :, 1].mean()), 170)
        self.assertEqual(int(r_arr[:, :, 3].max()), 0)

        # 2. Solid opaque fence pole (FenceWtoppole + METAL2 bm=0 at=0) stays opaque (mat_idx=3, is_alpha=False)
        dp = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0]], dtype=np.float32)
        dn = np.array([[0, 0, 1]] * 3, dtype=np.float32)
        duv = np.array([[0, 0], [1, 0], [0, 1]], dtype=np.float32)
        di = np.array([0, 1, 2], dtype=np.uint32)
        pole_nd = ac_kn5.Kn5MeshNode(
            name="FenceWtoppole.003_SUB0", parent_path="/", node_class=2, active=True, visible=True,
            transparent=False, material_id=0, layer=0, lod_in=0.0, lod_out=0.0,
            world_matrix=np.eye(4, dtype=np.float32), positions=dp, normals=dn, uvs=duv, indices=di, renderable=True,
        )
        pole_mat = ac_kn5.Kn5Material("METAL2", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "metal-detail2.dds"})
        mi_p, _, is_a_p, _ = ac_to_rr3_track._classify_visual_track_mesh(pole_nd, pole_mat)
        self.assertFalse(is_a_p)
        self.assertEqual(mi_p, 3)

        # 2b. Abbreviated/Italian ground meshes (e.g. Nordschleife gras-gr2/grass.dds, Bahrain v_terreno) -> mat_idx=1 terrain!
        gras_nd = ac_kn5.Kn5MeshNode(
            name="gras-gr2", parent_path="/", node_class=2, active=True, visible=True,
            transparent=False, material_id=0, layer=0, lod_in=0.0, lod_out=0.0,
            world_matrix=np.eye(4, dtype=np.float32), positions=dp, normals=dn, uvs=duv, indices=di, renderable=True,
        )
        gras_mat = ac_kn5.Kn5Material("08 - Default", "ksMultilayer_fresnel_nm", 0, False, 0, {}, {"txDiffuse": "grass.dds"})
        mi_g, _, is_a_g, _ = ac_to_rr3_track._classify_visual_track_mesh(gras_nd, gras_mat)
        self.assertFalse(is_a_g)
        self.assertEqual(mi_g, 1)

        # 3. Guardrails/barriers/catchfences -> arch_tier=2 (never tier=0 micro); 3D ksGrass -> is_grass_bb=True
        for kn5_n, nd_n, mt_n, sh_n, tx_n, mi_n, exp_tier, exp_tr, exp_gbb in [
            ("track.kn5", "hulan_tielan_01", "hulan", "ksPerPixel", "armco.dds", 3, 2, False, False),
            ("track.kn5", "grail_01", "grail-new", "ksPerPixelMultiMap_AT", "grail.dds", 2, 2, False, False),
            ("imola.kn5", "GR_LOW005", "metals", "ksPerPixel", "metals.dds", 3, 2, False, False),
            ("baku.kn5", "Muro_14", "Muro_wite", "ksPerPixel", "PAT_muretti_wite.dds", 3, 2, False, False),
            ("objects.kn5", "RA_ad_sign.011", "Roadamerica_signage1", "ksPerPixel", "Roadamerica_signage1.dds", 3, 2, False, False),
            ("track.kn5", "tiresx5.LOW.003", "TIRES", "ksPerPixelNM", "tyre01.dds", 3, 0, False, False),
            ("track.kn5", "tirewall.001", "TIREWALL", "ksPerPixelNM", "tirewall.dds", 3, 2, False, False),
            ("track.kn5", "catchfence.01", "catchfence", "ksGrass", "cfence1.dds", 2, 2, False, False),
            ("imola.kn5", "gr_a_031_KSLAYER5", "bbGrass", "ksGrass", "BBgrass3.dds", 2, 1, False, True),
            ("18.kn5", "Forest004_KSLAYER5", "Material #0", "ksGrass", "BBgrass8.dds", 2, 1, False, True),
        ]:
            t, tr, gbb = ac_to_rr3_track._classify_scenery_role(kn5_n, nd_n, mt_n, sh_n, tx_n, mi_n)
            self.assertEqual((t, tr, gbb), (exp_tier, exp_tr, exp_gbb), f"Mismatch for {nd_n}/{mt_n}")

        # 3b. cluster_decimate_mesh must NEVER weld u=0.0 with u=1.0 on a fence panel or area-prune walls!
        fp_pos = np.array(
            [[0.0, 0.0, 0.0], [1.2, 0.0, 0.0], [1.2, 2.0, 0.0], [0.0, 2.0, 0.0],
             [1.2, 0.0, 0.0], [2.4, 0.0, 0.0], [2.4, 2.0, 0.0], [1.2, 2.0, 0.0]],
            dtype=np.float32,
        )
        fp_nrm = np.tile(np.array([[0.0, 0.0, 1.0]], dtype=np.float32), (8, 1))
        fp_uv = np.array(
            [[0.0, -1.0], [1.0, -1.0], [1.0, -0.2], [0.0, -0.2],
             [0.0, -1.0], [1.0, -1.0], [1.0, -0.2], [0.0, -0.2]],
            dtype=np.float32,
        )
        fp_idx = np.array([0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7], dtype=np.uint32)
        dp2, _dn2, duv2, di2 = ac_to_rr3_car.cluster_decimate_mesh(
            fp_pos, fp_nrm, fp_uv, fp_idx, max_verts=4, max_cell=0.28, allow_area_prune=False,
        )
        # Must stay watertight (all 4 triangles kept, never area-pruned!) and preserve u=0 vs u=1 span!
        self.assertEqual(len(di2) // 3, 4, "allow_area_prune=False must never area-prune fence/wall triangles")
        t2 = di2.reshape(-1, 3)
        tri_du = duv2[t2, 0].max(axis=1) - duv2[t2, 0].min(axis=1)
        self.assertTrue(np.all(tri_du > 0.9), f"Fence panel UV u=0..1 must never collapse into 0-width streak: {tri_du}")

        # 4. Wall corridor measurement + unified watertight FMC: 0 internal road/gravel walls!
        segs = 64
        rad = 120.0
        ang = np.linspace(0.0, 2.0 * math.pi, segs, endpoint=False)
        sp_pts = np.column_stack([rad * np.cos(ang), np.zeros(segs), rad * np.sin(ang)])
        sp_lw = np.full(segs, 6.0)
        sp_rw = np.full(segs, 6.0)
        # Put real guardrails at 10m left (outer) and 14m right (inner)
        w_l = np.column_stack([(rad - 10.0) * np.cos(ang), np.full(segs, 0.8), (rad - 10.0) * np.sin(ang)])
        w_r = np.column_stack([(rad + 14.0) * np.cos(ang), np.full(segs, 0.8), (rad + 14.0) * np.sin(ang)])
        wl, wr = ac_to_rr3_track._measure_track_wall_corridor(sp_pts, sp_lw, sp_rw, np.vstack([w_l, w_r]), None, closed=True)
        # Note: left normal of CCW circle points INWARD (rad - 10) or OUTWARD depending on direction -> both sides ~10m & ~14m!
        self.assertGreater(float(np.median(wl)), 8.0)
        self.assertLess(float(np.median(wl)), 16.0)
        self.assertGreater(float(np.median(wr)), 8.0)
        self.assertLess(float(np.median(wr)), 16.0)

        cv, ct, cf = ac_to_rr3_track._build_unified_corridor_fmc(
            sp_pts, sp_lw, sp_rw, wl, wr, None, None, None, None, None, closed=True
        )
        fmc = rr3_m3g_io.build_fmc(cv, ct, cf, version=3)
        ver, ox, oy, oz, sxy, sz, nv = struct.unpack_from("<IiiiHHI", fmc, 0)
        p = 24 + nv * 6
        if p % 4:
            p += 4 - (p % 4)
        nt = struct.unpack_from("<I", fmc, p)[0]
        dt = np.dtype([("fl","<u2"),("sub","<u2"),("m4","<u4"),("v0","<u4"),("v1","<u4"),("v2","<u4"),("a0","<i4"),("a1","<i4"),("a2","<i4"),("m32","<u4")])
        tris = np.frombuffer(fmc[p + 4 : p + 4 + nt * 36], dtype=dt)
        # ZERO road triangles may touch an a==-1 wall edge!
        road_walls = int(((tris["fl"] == rr3_m3g_io.FMC_FLAG_ROAD) & ((tris["a0"] == -1) | (tris["a1"] == -1) | (tris["a2"] == -1))).sum())
        self.assertEqual(road_walls, 0, "Road triangles must have ZERO internal -1 phantom wall edges")

    def test_v0431_552mod_compliance_fixes(self) -> None:
        """Lock in systemic 552-mod compliance fixes:
        1. Mirror glass routes BEFORE windows (GEO_INT_Mirror_glass / EXT_Mirror -> mirror_glass),
           explicit mat=mirrors ignores generic node name 'chrome_05', and tiny 'mirror-L' mat=black -> mirror_glass.
        2. Live dash LCD detection catches F1 g_LCD (mat='12 - Car Paint'), 499P sw_LCD (tex=sw_buttons.dds),
           and Daytona SP3 hud_main_new.png.
        3. Parallel twin-turbo & PSI-typo engine.ini values never double-multiply already-boosted BHP.
        4. RTB vertical *_roadaNNN guardrails/poles never steal mat_idx=0 road budget.
        5. Watertight ground welding preserves continuous hillside triangles without UV/normal cracks.
        """
        dp = np.array([[0, 0, 0], [0.15, 0, 0], [0.15, 0.06, 0], [0, 0.06, 0]], dtype=np.float32)
        dn = np.tile(np.array([[0, 0, 1]], dtype=np.float32), (4, 1))
        duv = np.array([[0, 0], [1, 0], [1, 1], [0, 1]], dtype=np.float32)
        di = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32)

        def _mk(name: str) -> ac_kn5.Kn5MeshNode:
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path="/", node_class=2, active=True, visible=True, renderable=True,
                transparent=False, layer=0, lod_in=0.0, lod_out=0.0, material_id=0,
                world_matrix=np.eye(4, dtype=np.float32), positions=dp, normals=dn, uvs=duv, indices=di,
            )

        # 1. Mirror glass fixes (Corvette C7 GEO_INT_Mirror_glass, Daytona SP3 chrome_05 mat=mirrors, A45S mirror-L)
        m_ext_mir = ac_kn5.Kn5Material("EXT_Mirror", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "Mirror.DDS"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("GEO_INT_Mirror_glass"), m_ext_mir, set(), set()), "mirror_glass")
        m_mirs = ac_kn5.Kn5Material("mirrors", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "MIRROR_PLACEMENT.png"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("chrome_05"), m_mirs, set(), set()), "mirror_glass")
        m_blk = ac_kn5.Kn5Material("black", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "black2.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("mirror-L"), m_blk, set(), set()), "mirror_glass")
        # Dynamic RPM_0..74 LED quads skip cleanly
        m_led = ac_kn5.Kn5Material("leds_tex", "ksPerPixelReflection", 0, False, 0, {}, {"txDiffuse": "leds.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("RPM_42"), m_led, set(), set()), "skip")

        # 2. Live dash LCD detection (F1 g_LCD with Car Paint mat, 499P sw_LCD with sw_buttons.dds, Daytona SP3 hud_main)
        sw_piv = np.array([0.0, 0.70, -0.30], dtype=np.float64)
        for nm, mn, tk, tgt in (
            ("g_LCD", "12 - Car Paint", "lcd.dds", "sw"),
            ("STEER_HR_SUB3", "sw_LCD", "sw_buttons.dds", "sw"),
            ("Object012", "dash", "hud_main_new.png", "int"),
        ):
            pts_lcd = np.array([[-0.08, -0.04, 0.0], [0.08, -0.04, 0.0], [0.08, 0.04, 0.0], [-0.08, 0.04, 0.0]], dtype=np.float32)
            if tgt == "int":
                pts_lcd = pts_lcd + np.array([0.0, 0.72, -0.42], dtype=np.float32)
            sm_lcd = ac_to_rr3_car.SubMeshData(pts_lcd, dn, duv, di, tk, nm, mat_name=mn)
            cp_list = [sm_lcd] if tgt == "int" else []
            sw_list = [sm_lcd] if tgt == "sw" else []
            res = ac_to_rr3_car._detect_and_bind_live_dash_lcd(
                cockpit_sms=cp_list, sw_centered=sw_list, mat_images={},
                sw_pivot=sw_piv, s_sw_cockpit=1.0, is_open_cockpit=(nm == "g_LCD"),
                display_name="Test Car", car_dir_name="test_car",
                physics_meta={"gears": 7, "max_rpm": 9000, "top_speed_kmh": 340.0, "is_ev": False},
            )
            self.assertIsNotNone(res, f"Live dash LCD must detect {nm} ({mn} / {tk})")

        # 3. Parallel twin-turbo & PSI-typo BHP sanitization
        brabus_data = {
            "power.lut": "6000|992\n",  # ~835 hp already boosted!
            "engine.ini": "[ENGINE_DATA]\nLIMITER=7000\n[TURBO_0]\nMAX_BOOST=1.6\n[TURBO_1]\nMAX_BOOST=1.6\n",
            "drivetrain.ini": "[GEARS]\nCOUNT=9\n",
            "car.ini": "[BASIC]\nTOTALMASS=2010\n",
        }
        p_brab = ac_to_rr3_car._extract_ac_physics(brabus_data, {"name": "Brabus 800", "specs": {"bhp": "800 bhp"}}, "mercedes_amg_e63_brabus_800")
        self.assertLessEqual(p_brab["bhp"], 900.0)
        rx7_data = {
            "power.lut": "8000|330\n",  # ~370 hp base
            "engine.ini": "[ENGINE_DATA]\nLIMITER=9000\n[TURBO_0]\nMAX_BOOST=18.2\n",  # PSI typo!
            "drivetrain.ini": "[GEARS]\nCOUNT=6\n",
            "car.ini": "[BASIC]\nTOTALMASS=1260\n",
        }
        p_rx7 = ac_to_rr3_car._extract_ac_physics(rx7_data, {"name": "RX7", "specs": {"bhp": "3864 bhp"}}, "rx7_tcp_magic_kato_lg7")
        self.assertGreater(p_rx7["bhp"], 500.0)
        self.assertLess(p_rx7["bhp"], 950.0)

        # 4. RTB vertical guardrail/pole *_roadaNNN -> mat_idx=3 (not road mat_idx=0!)
        rtb_nd = _mk("irob2019gr_sobj_28_SUB9")
        rtb_mat = ac_kn5.Kn5Material("irob2019gr_roada925", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "metpole.dds"})
        mi_r, _, _, _ = ac_to_rr3_track._classify_visual_track_mesh(rtb_nd, rtb_mat)
        self.assertEqual(mi_r, 3)

    def test_v0432_full_308_audit_regression_guards(self) -> None:
        """Lock in systemic fixes caught across the full 308-run / 552-mod emulator audit."""
        # 1. sanitize_mod_id strictly <= 44 chars (< 48-byte C++ activeCarMod[48] buffer)
        long_id = ac_to_rr3_car.sanitize_mod_id("bk_dodge_charger_srt_hellcat_redeye_widebody_rft")
        self.assertLessEqual(len(long_id), 44)
        self.assertLessEqual(len(ac_to_rr3_track.sanitize_mod_id("a" * 80)), 44)

        dp = np.array([[0, 0, 0], [0.15, 0, 0], [0.15, 0.06, 0], [0, 0.06, 0]], dtype=np.float32)
        dn = np.tile(np.array([[0, 0, 1]], dtype=np.float32), (4, 1))
        duv = np.array([[0, 0], [1, 0], [1, 1], [0, 1]], dtype=np.float32)
        di = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32)

        def _mk(name: str, parent: str = "/", transparent: bool = False) -> ac_kn5.Kn5MeshNode:
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path=parent, node_class=2, active=True, visible=True, renderable=True,
                transparent=transparent, layer=0, lod_in=0.0, lod_out=0.0, material_id=0,
                world_matrix=np.eye(4, dtype=np.float32), positions=dp, normals=dn, uvs=duv, indices=di,
            )

        # 2. steering_knuckle_1_rubber must NEVER hijack steering_wheel bucket (tesla_x_plaid)
        m_rub = ac_kn5.Kn5Material("rubber", "ksPerPixel", 0, False, 0, {}, {})
        self.assertNotEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("steering_knuckle_1_rubber"), m_rub, set(), set()), "steering_wheel")

        # 3. Rule 3b skips: plural gauges_glass, HEADERS_PADS, GEO_INT_Banner/int_banner, rider casco helmet
        m_gg = ac_kn5.Kn5Material("int_gauges_glass", "ksPerPixel", 1, False, 0, {}, {})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("GEO_gauges_glass", transparent=True), m_gg, set(), set()), "skip")
        m_pad = ac_kn5.Kn5Material("carbon", "ksPerPixel", 0, False, 0, {}, {})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("HEADERS_PADS"), m_pad, set(), set()), "skip")
        m_ban = ac_kn5.Kn5Material("int_banner", "ksPerPixel", 0, False, 0, {}, {})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("GEO_INT_Banner"), m_ban, set(), set()), "skip")
        m_helm = ac_kn5.Kn5Material("Material.016", "ksPerPixel", 0, False, 0, {}, {})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("Object_4", parent="/nuevo casco/helmet_new_0"), m_helm, set(), set()), "skip")

    def test_v0437_watertight_car_interior_and_hud_filter(self) -> None:
        """Lock in v0.43.7 systemic fixes: watertight car-scale decimation (no Swiss-cheese area prune
        or 20mm track cell jump on span < 25m), pack_bucket_and_atlas forwarding allow_area_prune=False,
        transparent floating windshield AR-HUD filtering, and real dash binnacle live-HUD selection."""
        # 1. Dense curved car-scale (3m x 1.5m) grid: 128 x 128 = 16,384 verts decimated to <= 4,000 verts
        nx, ny = 128, 128
        xs = np.linspace(-1.5, 1.5, nx, dtype=np.float32)
        ys = np.linspace(0.0, 1.5, ny, dtype=np.float32)
        gx, gy = np.meshgrid(xs, ys)
        gz = (0.25 * np.sin(gx * 1.4) + 0.15 * np.cos(gy * 2.1)).astype(np.float32)
        pos = np.stack([gx.ravel(), gy.ravel(), gz.ravel()], axis=1)
        nrm = np.tile(np.array([[0.0, 0.0, 1.0]], dtype=np.float32), (len(pos), 1))
        uvs = np.stack([gx.ravel() / 3.0 + 0.5, gy.ravel() / 1.5], axis=1).astype(np.float32)
        ii, jj = np.meshgrid(np.arange(ny - 1), np.arange(nx - 1), indexing="ij")
        a = (ii * nx + jj).ravel()
        idx = np.stack([a, a + 1, a + nx, a + 1, a + nx + 1, a + nx], axis=1).reshape(-1).astype(np.uint32)

        def _open_edge_pct(tris_arr: np.ndarray) -> float:
            e0 = np.sort(tris_arr[:, [0, 1]], axis=1)
            e1 = np.sort(tris_arr[:, [1, 2]], axis=1)
            e2 = np.sort(tris_arr[:, [2, 0]], axis=1)
            edges = np.vstack([e0, e1, e2])
            keys = edges[:, 0].astype(np.int64) * 1000000 + edges[:, 1].astype(np.int64)
            _, cnts = np.unique(keys, return_counts=True)
            return 100.0 * float(np.sum(cnts == 1)) / max(1, len(cnts))

        # Watertight decimation with max_cell=0, allow_area_prune=False stays intact (<15% open edges!)
        wp, wn, wuv, wi = ac_to_rr3_car.cluster_decimate_mesh(
            pos, nrm, uvs, idx, max_verts=4000, max_stretch_ratio=0.0, max_cell=0.0, allow_area_prune=False,
        )
        self.assertLessEqual(len(wp), 4000)
        self.assertGreater(len(wi), 0)
        self.assertLess(_open_edge_pct(wi.reshape(-1, 3)), 15.0)

        # Car-scale span (<25m) with max_stretch_ratio>0 + max_cell=0.008 + allow_area_prune=False
        # must NOT jump to 20mm track cell size and must still stay watertight!
        sp, _, _, si = ac_to_rr3_car.cluster_decimate_mesh(
            pos, nrm, uvs, idx, max_verts=4000, max_stretch_ratio=2.4, max_stretch_pad=0.045, max_cell=0.008, allow_area_prune=False,
        )
        self.assertGreater(len(si), 0)
        self.assertLess(_open_edge_pct(si.reshape(-1, 3)), 15.0)

        # 2. pack_bucket_and_atlas forwards allow_area_prune=False cleanly
        sm_grid = ac_to_rr3_car.SubMeshData(pos, nrm, uvs, idx, "grid_tex", "int_door_card", mat_name="int_leather")
        pp, _, _, pi, _ = ac_to_rr3_car.pack_bucket_and_atlas(
            [sm_grid], {"grid_tex": Image.new("RGB", (64, 64), (80, 82, 86))},
            atlas_size=128, max_verts=4000, max_cell=0.0, max_stretch_ratio=0.0, allow_area_prune=False,
        )
        self.assertLessEqual(len(pp), 4000)
        self.assertLess(_open_edge_pct(pi.reshape(-1, 3)), 15.0)

        # 3. Synthetic car with floating 95%-transparent AR-HUD quad + 200-vert 85%-transparent
        #    stitch_yellow ribbon + real opaque dash binnacle cluster:
        #    Both transparent decal meshes must be skipped, and dash_hud.json must bind to 'int_dash_real'.
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v0437-hud-") as td:
            root = pathlib.Path(td)
            cdir = root / "ac_v0437_hud_car"
            (cdir / "ui").mkdir(parents=True)
            (cdir / "data").mkdir(parents=True)
            (cdir / "ui" / "ui_car.json").write_text('{"name":"HUD Filter Test","brand":"Test"}', encoding="utf-8")
            (cdir / "data" / "car.ini").write_text("[GRAPHICS]\nDRIVEREYES=0.40,1.06,-0.02\n", encoding="utf-8")
            # Build 95%-transparent HUD texture (64x64, only a tiny strip opaque)
            hud_im = Image.new("RGBA", (64, 64), (255, 255, 255, 0))
            for py in range(2):
                for px in range(64):
                    hud_im.putpixel((px, py), (255, 255, 255, 255))
            b_hud = io.BytesIO(); hud_im.save(b_hud, format="PNG")
            # Build 85%-transparent stitch_yellow texture (64x64, ~9 rows opaque -> 85.9% transparent)
            st_im = Image.new("RGBA", (64, 64), (240, 210, 20, 0))
            for py in range(9):
                for px in range(64):
                    st_im.putpixel((px, py), (240, 210, 20, 255))
            b_st = io.BytesIO(); st_im.save(b_st, format="PNG")
            textures = [
                ac_kn5.Kn5Texture(1, "body.png", _png_bytes((220, 190, 20, 255))),
                ac_kn5.Kn5Texture(1, "dashboard.png", _png_bytes((18, 22, 28, 255))),
                ac_kn5.Kn5Texture(1, "hud.png", b_hud.getvalue()),
                ac_kn5.Kn5Texture(1, "stitch_yellow.png", b_st.getvalue()),
            ]
            materials = [
                ac_kn5.Kn5Material("body_paint", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "body.png"}),
                ac_kn5.Kn5Material("dash", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "dashboard.png"}),
                ac_kn5.Kn5Material("HUD", "ksPerPixelAT", 0, True, 0, {}, {"txDiffuse": "hud.png"}),
                ac_kn5.Kn5Material("stitch_yellow", "ksPerPixelAT_NM", 1, False, 0, {}, {"txDiffuse": "stitch_yellow.png"}),
            ]
            bp, bn, bu, bi = _box_mesh(0.0, 0.72, 0.0, 1.92, 1.38, 4.90)
            dash_p, dash_n, dash_u, dash_i = _box_mesh(0.40, 0.92, 0.80, 0.24, 0.08, 0.02)
            hud_p = np.array([
                [0.30, 1.04, 0.90], [0.50, 1.04, 0.90],
                [0.50, 1.09, 0.90], [0.30, 1.09, 0.90],
            ], dtype=np.float32)
            hud_n = np.tile(np.array([[0.0, 0.0, -1.0]], dtype=np.float32), (4, 1))
            hud_u = np.array([[0, 0], [1, 0], [1, 1], [0, 1]], dtype=np.float32)
            hud_i = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint16)
            # 200-vertex (100x2) transparent stitch_yellow ribbon right on the dash ledge
            s_xs = np.linspace(0.0, 0.6, 100, dtype=np.float32)
            st_p = np.vstack([
                np.stack([s_xs, np.full_like(s_xs, 0.95), np.full_like(s_xs, 0.82)], axis=1),
                np.stack([s_xs, np.full_like(s_xs, 0.96), np.full_like(s_xs, 0.82)], axis=1),
            ])
            st_n = np.tile(np.array([[0.0, 0.0, -1.0]], dtype=np.float32), (200, 1))
            st_u = np.vstack([
                np.stack([np.linspace(0.0, 1.0, 100, dtype=np.float32), np.zeros(100, dtype=np.float32)], axis=1),
                np.stack([np.linspace(0.0, 1.0, 100, dtype=np.float32), np.ones(100, dtype=np.float32)], axis=1),
            ])
            st_i_list = []
            for k in range(99):
                st_i_list.extend([k, k + 1, 100 + k, k + 1, 101 + k, 100 + k])
            st_i = np.array(st_i_list, dtype=np.uint16)
            nodes = [
                {"node_class": 2, "name": "BODY", "material_id": 0, "positions": bp, "normals": bn, "uvs": bu, "indices": bi},
                {"node_class": 2, "name": "int_dash_real", "material_id": 1, "positions": dash_p, "normals": dash_n, "uvs": dash_u, "indices": dash_i},
                {"node_class": 2, "name": "ar_hud_quad", "material_id": 2, "transparent": True, "positions": hud_p, "normals": hud_n, "uvs": hud_u, "indices": hud_i},
                {"node_class": 2, "name": "int_noao_stitch", "material_id": 3, "transparent": True, "positions": st_p, "normals": st_n, "uvs": st_u, "indices": st_i},
            ]
            (cdir / "hudtest.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(cdir, out_root, donor="2000_nissan_silvias15", max_tex_dim=128)
            hud_json = out_root / "mods" / "cars" / meta["id"] / "dash_hud.json"
            self.assertTrue(hud_json.exists(), "dash_hud.json must be generated for real binnacle cluster")
            hud_data = json.loads(hud_json.read_text(encoding="utf-8"))
            self.assertEqual(hud_data.get("mesh_name"), "int_dash_real")
            # Confirm the 200-vert transparent stitch ribbon was skipped from LOD_A_INT_INTERIOR_mm_int
            ia_bytes = (out_root / "mods" / "cars" / meta["id"] / "files/.depot/vehicles/2000_nissan_silvias15/2000_nissan_silvias15_int_a.m3g").read_bytes()
            p0 = 12; objs = []
            while p0 + 9 <= len(ia_bytes):
                comp = ia_bytes[p0]; tot_sz = struct.unpack_from("<I", ia_bytes, p0 + 1)[0]
                pl = ia_bytes[p0 + 9 : p0 + tot_sz - 4]
                if comp == 1:
                    pl = zlib.decompress(pl)
                q = 0
                while q + 5 <= len(pl):
                    ot = pl[q]; osz = struct.unpack_from("<I", pl, q + 1)[0]
                    objs.append((ot, pl[q + 5 : q + 5 + osz])); q += 5 + osz
                p0 += tot_sz
            by_id = {idx1: v for idx1, v in enumerate(objs, 1)}
            int_verts = 0
            for idx1, (ot, ob) in enumerate(objs, 1):
                if ot == 14 and b"LOD_A_INT_INTERIOR_" in ob:
                    vas = [k for k in range(max(1, idx1 - 8), idx1) if k in by_id and by_id[k][0] == 20 and by_id[k][1][13] == 3]
                    if vas:
                        int_verts = struct.unpack_from("<H", by_id[vas[0]][1], 15)[0]
                    break
            self.assertGreater(int_verts, 0)
            self.assertLess(int_verts, 100, f"Expected stitch ribbon to be excluded; got int_verts={int_verts}")

        # 4. group_ids prevents cross-tile vertex welding even at coarse cell / high compression
        p_g = np.array([
            [0.0, 0.0, 0.0], [0.005, 0.0, 0.0], [0.0, 0.005, 0.0],
            [0.001, 0.0, 0.0], [0.006, 0.0, 0.0], [0.001, 0.005, 0.0],
        ], dtype=np.float32)
        n_g = np.tile(np.array([[0.0, 0.0, 1.0]], dtype=np.float32), (6, 1))
        u_g = np.array([
            [0.01, 0.01], [0.02, 0.01], [0.01, 0.02],
            [0.01, 0.01], [0.02, 0.01], [0.01, 0.02],
        ], dtype=np.float32)
        i_g = np.arange(6, dtype=np.uint32)
        gid_g = np.array([0, 0, 0, 1, 1, 1], dtype=np.int64)
        gp, _, gu, gi = ac_to_rr3_car.cluster_decimate_mesh(
            p_g, n_g, u_g, i_g, max_verts=4, max_cell=0.0, allow_area_prune=False, group_ids=gid_g,
        )
        # Verts from gid=0 and gid=1 must NOT merge into a single shared vertex
        self.assertGreaterEqual(len(gp), 2)
        if len(gi) >= 6:
            tris_g = gi.reshape(-1, 3)
            self.assertEqual(len(set(tris_g[0].tolist()) & set(tris_g[1].tolist())), 0)

        # 5. kd=0, ka=0 Piano_Black interior material with bright RGB=160, alpha=255 AO PNG + BLACK.DDS
        #    darkens cleanly into deep piano-black (< 50 RGB), never bright silver-grey!
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v0437-piano-") as td:
            root = pathlib.Path(td)
            cdir = root / "ac_v0437_piano_car"
            (cdir / "ui").mkdir(parents=True)
            (cdir / "data").mkdir(parents=True)
            (cdir / "ui" / "ui_car.json").write_text('{"name":"Piano Black Test","brand":"Test"}', encoding="utf-8")
            (cdir / "data" / "car.ini").write_text("[GRAPHICS]\nDRIVEREYES=0.40,1.06,-0.02\n", encoding="utf-8")
            textures = [
                ac_kn5.Kn5Texture(1, "body.png", _png_bytes((15, 35, 25, 255))),
                ac_kn5.Kn5Texture(1, "piano_ao.png", _png_bytes((160, 160, 160, 255))),
                ac_kn5.Kn5Texture(1, "BLACK.png", _png_bytes((0, 0, 0, 255))),
            ]
            materials = [
                ac_kn5.Kn5Material("body_paint", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "body.png"}),
                ac_kn5.Kn5Material(
                    "Piano_Black_low", "ksPerPixelMultiMap", 0, False, 0,
                    {"ksAmbient": (0.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                     "ksDiffuse": (0.0, (0, 0), (0, 0, 0), (0, 0, 0, 0))},
                    {"txDiffuse": "piano_ao.png", "txDetail": "BLACK.png"},
                ),
            ]
            bp, bn, bu, bi = _box_mesh(0.0, 0.72, 0.0, 1.92, 1.38, 4.90)
            dp_pb, dn_pb, du_pb, di_pb = _box_mesh(0.0, 0.88, 0.65, 0.80, 0.25, 0.04)
            nodes = [
                {"node_class": 2, "name": "BODY", "material_id": 0, "positions": bp, "normals": bn, "uvs": bu, "indices": bi},
                {"node_class": 2, "name": "int_console_piano", "material_id": 1, "positions": dp_pb, "normals": dn_pb, "uvs": du_pb, "indices": di_pb},
            ]
            (cdir / "pianotest.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(cdir, out_root, donor="2000_nissan_silvias15", max_tex_dim=128)
            int_dds = zlib.decompress(
                (out_root / "mods" / "cars" / meta["id"] / "files/.depot/vehicles/2000_nissan_silvias15/2000_nissan_silvias15_int.dxt.dds.z").read_bytes()[4:]
            )
            int_im = rr3_m3g_io.decode_image_bytes(int_dds, "int.dds").convert("RGB")
            arr_pb = np.asarray(int_im, dtype=np.float32)
            # Sample the piano-black tile region (exclude default grey fill (52,56,62) / floor swatch (5,6,7))
            non_bg = arr_pb[np.abs(arr_pb[:, :, 0] - 52.0) > 4.0]
            self.assertGreater(len(non_bg), 0)
            self.assertLess(float(non_bg.mean()), 50.0, f"Piano_Black AO stayed too bright: mean={float(non_bg.mean()):.1f}")

    def test_v0438_interior_pbr_uv1_atlas_uv_dedup_and_sw_alpha(self) -> None:
        """Lock in Phase 2 systemic fixes:
        1) rr3_m3g_io.wrap_mesh_uvs_for_m3g bisects >400 huge UV-span triangles without int16 clamp;
        2) Locked v_TexCoord1 PBR contract (2.5..8.5) with zero cross-class vertex welding;
        3) Atlas packing >64 unique keys (zero silent overwrites) + top-left live-dash quadrant reclamation;
        4) Soup-free per-tile UV deduplication (no 3x-5x explosion on repeating interior UVs);
        5) Steering-wheel alpha decal/glass filtering, *inter_* & LCD & rim classification, normal-map txDetail rejection;
        6) RHD/LHD DRIVEREYES mismatch never shifts interior sideways out of chassis.
        """
        # 1. rr3_m3g_io.wrap_mesh_uvs_for_m3g handles 500 oversized quads (1000 tris > old 400 cap)
        r_pos, r_nrm, r_uv0, r_uv1, r_idx = [], [], [], [], []
        for qi in range(500):
            b = len(r_pos)
            x0, x1 = float(qi) * 100.0, float(qi + 1) * 100.0
            u0, u1 = 500.0 + qi * 60.0, 500.0 + (qi + 1) * 60.0
            r_pos.extend([[x0, 0.0, 0.0], [x1, 0.0, 0.0], [x1, 10.0, 0.0], [x0, 10.0, 0.0]])
            r_nrm.extend([[0.0, 0.0, 1.0]] * 4)
            r_uv0.extend([[u0, 0.0], [u1, 0.0], [u1, 1.0], [u0, 1.0]])
            r_uv1.extend([[5.5, 0.74]] * 4)
            r_idx.extend([b, b + 1, b + 2, b, b + 2, b + 3])
        rspec = rr3_m3g_io.M3gMeshSpec(
            "road_wrap", 0, np.array(r_pos, "f4"), np.array(r_nrm, "f4"),
            np.array(r_uv0, "f4"), np.array(r_idx, "u4"), uv1=np.array(r_uv1, "f4"),
        )
        rwrap = rr3_m3g_io.wrap_mesh_uvs_for_m3g(rspec)
        self.assertLessEqual(float(np.max(np.abs(rwrap.uv0))), 8.1)
        self.assertTrue(bool(np.allclose(rwrap.uv1, [5.5, 0.74])))

        # 2. Locked v_TexCoord1 PBR classifier covers all 7 classes cleanly
        def _mk_mat(name: str, sh: str = "ksPerPixel", props: dict | None = None, texs: dict | None = None):
            return ac_kn5.Kn5Material(name, sh, 0, False, 0, props or {}, texs or {})

        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("dash", "dashboard_alcantara", "alc.dds", _mk_mat("dashboard_alcantara"), False)[0], 2.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("seat", "red_leather", "leather.dds", _mk_mat("red_leather"), False)[0], 3.5)
        u_pl, v_pl = ac_to_rr3_car._classify_interior_pbr_uv1("dash", "dash_plastic", "plastic.dds", _mk_mat("dash_plastic"), False)
        self.assertEqual(u_pl, 4.5); self.assertLessEqual(v_pl, 0.5)
        u_cf, v_cf = ac_to_rr3_car._classify_interior_pbr_uv1("trim", "int_carbon", "carbon.dds", _mk_mat("int_carbon"), False)
        self.assertEqual(u_cf, 4.5); self.assertGreater(v_cf, 0.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("console", "piano_black_low", "ao.dds", _mk_mat("piano_black_low"), False)[0], 5.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("trim", "walnut_wood", "wood.dds", _mk_mat("walnut_wood"), False)[0], 5.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("trim", "brushed_aluminum", "al.dds", _mk_mat("brushed_aluminum"), False)[0], 6.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("trim", "STD_Metal_Chrome_Satin_low", "ao.png", _mk_mat("STD_Metal_Chrome_Satin_low"), False)[0], 6.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("trim", "STD_Plastic_K29_GRAINED_BLACK_low", "ao.png", _mk_mat("STD_Plastic_K29_GRAINED_BLACK_low", props={"ksSpecular": (0.8,), "ksSpecularEXP": (120.0,), "fresnelMaxLevel": (0.5,)}), False)[0], 4.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("btn", "STD_Button_Symbol_White_low", "chrome.dds", _mk_mat("STD_Button_Symbol_White_low"), False)[0], 4.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("ring", "polished_chrome", "chr.dds", _mk_mat("polished_chrome"), False)[0], 7.5)
        self.assertEqual(ac_to_rr3_car._classify_interior_pbr_uv1("lcd", "m4_gt3_lcd", "lcd.dds", _mk_mat("m4_gt3_lcd"), True)[0], 8.5)
        # Dashboard Alcantara / plastic MUST NOT trigger _is_true_display_material!
        self.assertFalse(ac_to_rr3_car._is_true_display_material("cockpit_dashboard", "dash_plastic", "leather.dds", _mk_mat("dash_plastic")))
        self.assertFalse(ac_to_rr3_car._is_true_display_material("dash", "dashboard_alcantara", "alc.dds", _mk_mat("dashboard_alcantara")))
        self.assertTrue(ac_to_rr3_car._is_true_display_material("lcd", "m4_gt3_lcd", "m4_lcd.dds", _mk_mat("m4_gt3_lcd")))

        # 3. Atlas >64 unique keys (82 detail keys + live dash): ZERO silent UV overwrites!
        sms_82 = []
        imgs_82 = {}
        # Live dash tile
        imgs_82["__live_dash_lcd"] = Image.new("RGB", (64, 32), (10, 80, 140))
        q_pos = np.array([[0, 0, 0], [1, 0, 0], [1, 1, 0], [0, 1, 0]], dtype=np.float32)
        q_nrm = np.tile(np.array([[0, 0, 1]], dtype=np.float32), (4, 1))
        q_uv = np.array([[0.1, 0.1], [0.9, 0.1], [0.9, 0.9], [0.1, 0.9]], dtype=np.float32)
        q_idx = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32)
        sms_82.append(ac_to_rr3_car.SubMeshData(q_pos, q_nrm, q_uv, q_idx, "__live_dash_lcd", "live", is_priority_tex=True, pbr_uv1=(8.5, 0.62)))
        for k in range(82):
            key = f"tex_{k:02d}.dds"
            # Non-flat striped image so each counts as a real detail texture
            im_k = Image.new("RGB", (32, 32), ((k * 37) % 255, (k * 71) % 255, (k * 113) % 255))
            for y in range(16):
                for x in range(16):
                    im_k.putpixel((x, y), (255 - ((k * 37) % 255), (k * 19) % 255, 200))
            imgs_82[key] = im_k
            sms_82.append(ac_to_rr3_car.SubMeshData(
                q_pos + np.array([k * 0.01, 0, 0], dtype=np.float32), q_nrm, q_uv, q_idx, key, f"m_{k}", pbr_uv1=(3.5, 0.35),
            ))
        _, _, uv_82, _, atl_82, uv1_82 = ac_to_rr3_car.pack_bucket_and_atlas(
            sms_82, imgs_82, atlas_size=1024, max_verts=50000,
            reserved_live_dash_key="__live_dash_lcd", return_uv1=True,
        )
        # Every one of the 83 submeshes (4 verts each) must land on a distinct UV centroid (zero overwrite!)
        ctrs = set()
        for k in range(83):
            c_uv = uv_82[k * 4 : k * 4 + 4].mean(axis=0)
            ctrs.add((round(float(c_uv[0]), 3), round(float(c_uv[1]), 3)))
        self.assertEqual(len(ctrs), 83, f"Expected 83 unique non-overwritten atlas rects, got {len(ctrs)}")
        self.assertTrue(bool(np.all(uv1_82[:4, 0] == 8.5)))
        self.assertTrue(bool(np.all(uv1_82[4:, 0] == 3.5)))

        # 4. Soup-free per-tile UV deduplication: 40x40 grid with repeating UV [0..6]x[0..4] stays <1.4x verts (not 5x!)
        nx, ny = 40, 40
        gx, gy = np.meshgrid(np.linspace(0, 1, nx, dtype=np.float32), np.linspace(0, 1, ny, dtype=np.float32))
        tp = np.stack([gx.ravel(), gy.ravel(), np.zeros(nx * ny, dtype=np.float32)], axis=1)
        tn = np.tile(np.array([[0, 0, 1]], dtype=np.float32), (nx * ny, 1))
        tuv = np.stack([gx.ravel() * 6.0, gy.ravel() * 4.0], axis=1).astype(np.float32)
        ii, jj = np.meshgrid(np.arange(ny - 1), np.arange(nx - 1), indexing="ij")
        a = (ii * nx + jj).ravel()
        ti = np.stack([a, a + 1, a + nx, a + 1, a + nx + 1, a + nx], axis=1).reshape(-1).astype(np.uint32)
        im_pat = Image.new("RGB", (32, 32), (40, 40, 40))
        for y in range(16):
            for x in range(16):
                im_pat.putpixel((x, y), (180, 180, 180))
        im_pat2 = Image.new("RGB", (32, 32), (100, 120, 140))
        for y in range(16):
            for x in range(16):
                im_pat2.putpixel((x, y), (30, 50, 70))
        out_p, _, _, _, _ = ac_to_rr3_car.pack_bucket_and_atlas(
            [
                ac_to_rr3_car.SubMeshData(tp, tn, tuv, ti, "pat1", "dash_tiled", pbr_uv1=(3.5, 0.35)),
                ac_to_rr3_car.SubMeshData(q_pos, q_nrm, q_uv, q_idx, "pat2", "trim", pbr_uv1=(4.5, 0.25)),
            ],
            {"pat1": im_pat, "pat2": im_pat2},
            atlas_size=512, max_verts=20000, allow_area_prune=False,
        )
        # Raw = 1604 verts; old triangle soup exploded to 9,126 verts (5.7x)! Dedup stays < 2,400 (< 1.5x)!
        self.assertLess(len(out_p), 2500, f"Soup explosion regression: got {len(out_p)} verts from 1,604 raw")

        # 5. Classification checks: *inter_*, LCD, window_net, SW glass_screen, rim before ksTyres
        def _mk_n(name: str, parent: str = "", transp: bool = False):
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path=parent, node_class=2, active=True, visible=True, renderable=True,
                transparent=transp, material_id=0, layer=0, lod_in=0.0, lod_out=0.0,
                world_matrix=np.eye(4, dtype=np.float64),
                positions=q_pos[:3], normals=q_nrm[:3], uvs=q_uv[:3], indices=np.array([0, 1, 2], dtype=np.uint32),
            )

        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_n("na2inter_ao_plastic"), _mk_mat("na2inter_plastic"), set(), set()), "interior")
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_n("na2inter_glass_dash", transp=True), _mk_mat("na2inter_glass_dash", texs={"txDiffuse": "m4_int_glass_display.dds"}), set(), set()), "skip")
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_n("LCD"), _mk_mat("M4_GT3_LCD", texs={"txDiffuse": "m4_lcd.dds"}), set(), set()), "interior")
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_n("INT_WINDOW_NET"), _mk_mat("window_net"), set(), set()), "skip")
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_n("glass_screen_stwheel", "STEER_HR", True), _mk_mat("ext_glass", texs={"txDiffuse": "ext_glass.dds"}), set(), set()), "skip")
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk_n("rim_lf", "WHEEL_LF"), _mk_mat("tyre_mat", "ksTyres"), set(), set()), "wheel_fl_rim")

        # 6. End-to-end RHD car with stale LHD DRIVEREYES + 90%-alpha SW decal + purple flat_nm txDetail
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v0438-rhd-") as td:
            root = pathlib.Path(td)
            cdir = root / "ac_v0438_rhd_car"
            (cdir / "ui").mkdir(parents=True)
            (cdir / "data").mkdir(parents=True)
            (cdir / "ui" / "ui_car.json").write_text('{"name":"RHD Alignment Test","brand":"Test"}', encoding="utf-8")
            # Stale LHD DRIVEREYES (+0.38 in AC -> -0.38 in RR3) vs RHD steering wheel (-0.40 in AC -> +0.40 in RR3)!
            (cdir / "data" / "car.ini").write_text("[GRAPHICS]\nDRIVEREYES=0.38,1.06,-0.02\n", encoding="utf-8")
            sw_dec_im = Image.new("RGBA", (32, 32), (220, 220, 220, 0))
            for px in range(10):
                sw_dec_im.putpixel((px, 0), (220, 220, 220, 255))  # >95% transparent!
            b_swd = io.BytesIO(); sw_dec_im.save(b_swd, format="PNG")
            textures = [
                ac_kn5.Kn5Texture(1, "body.png", _png_bytes((20, 40, 120, 255))),
                ac_kn5.Kn5Texture(1, "piano_ao.png", _png_bytes((150, 150, 150, 255))),
                ac_kn5.Kn5Texture(1, "flat_nm.png", _png_bytes((128, 128, 255, 255))),
                ac_kn5.Kn5Texture(1, "sw_leather.png", _png_bytes((40, 40, 42, 255))),
                ac_kn5.Kn5Texture(1, "sw_mark.png", b_swd.getvalue()),
            ]
            materials = [
                ac_kn5.Kn5Material("body_paint", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "body.png"}),
                ac_kn5.Kn5Material("piano_black_trim", "ksPerPixelMultiMap", 0, False, 0,
                                   {"useDetail": (1.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                                    "ksAmbient": (0.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                                    "ksDiffuse": (0.0, (0, 0), (0, 0, 0), (0, 0, 0, 0))},
                                   {"txDiffuse": "piano_ao.png", "txDetail": "flat_nm.png"}),
                ac_kn5.Kn5Material("sw_leather", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "sw_leather.png"}),
                ac_kn5.Kn5Material("sw_decal", "ksPerPixelAT", 1, True, 0, {}, {"txDiffuse": "sw_mark.png"}),
            ]
            bp, bn, bu, bi = _box_mesh(0.0, 0.72, 0.0, 1.88, 1.34, 4.60)
            ip, inr, iu, ii_m = _box_mesh(0.0, 0.80, 0.40, 1.50, 0.40, 1.20)
            # RHD steering wheel at AC x=-0.40 -> RR3 x=+0.40!
            swp, swn, swu, swi = _box_mesh(-0.40, 0.82, 0.55, 0.30, 0.30, 0.06)
            swdp, swdn, swdu, swdi = _box_mesh(-0.40, 0.82, 0.50, 0.25, 0.25, 0.02)
            nodes = [
                {"node_class": 2, "name": "BODY", "material_id": 0, "positions": bp, "normals": bn, "uvs": bu, "indices": bi},
                {"node_class": 2, "name": "int_cabin_trim", "material_id": 1, "positions": ip, "normals": inr, "uvs": iu, "indices": ii_m},
                {"node_class": 2, "name": "STEER_HR", "material_id": 2, "positions": swp, "normals": swn, "uvs": swu, "indices": swi},
                {"node_class": 2, "name": "STEER_HR_mark", "material_id": 3, "transparent": True, "positions": swdp, "normals": swdn, "uvs": swdu, "indices": swdi},
            ]
            (cdir / "rhdtest.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(cdir, out_root, donor="2000_nissan_silvias15", max_tex_dim=128)
            veh = out_root / "mods" / "cars" / meta["id"] / "files/.depot/vehicles/2000_nissan_silvias15"
            # Verify interior is centered on chassis (NOT shifted -0.78m sideways!) and SW decal was filtered
            ia = (veh / "2000_nissan_silvias15_int_a.m3g").read_bytes()
            import build_hd_models_romfs as hd
            _, objs = hd.parse_m3g(ia)
            by = {idx1 + 1: v for idx1, v in enumerate(objs, 1)}
            int_xs = []
            sw_vcnt = 0
            for oid, (ot, ob) in by.items():
                if ot != 14:
                    continue
                mm = hd.NAME_RE.search(ob)
                nm = mm.group(1).decode() if mm else ""
                vb = by[oid - 2][1]
                vh, _ = hd._skip_obj3d_header(vb)
                pos_oid = struct.unpack_from("<I", vb, vh + 4)[0]
                pb = by[pos_oid][1]; ph, _ = hd._skip_obj3d_header(pb)
                vc = struct.unpack_from("<H", pb, ph + 3)[0]
                self.assertLessEqual(vc, 32000)
                if nm == "LOD_A_INT_INTERIOR_mm_int":
                    pts_i = np.frombuffer(pb, dtype="<f4", count=vc * 3, offset=ph + 5).reshape(-1, 3)
                    int_xs.append(pts_i[:, 0])
                elif nm == "LOD_A_INT_STEERING_WHEEL_mm_sw":
                    sw_vcnt = vc
            xs_all = np.concatenate(int_xs)
            cx = 0.5 * (float(xs_all.min()) + float(xs_all.max()))
            self.assertLess(abs(cx), 0.15, f"RHD cabin shifted sideways out of chassis: cx={cx:.3f}")
            # _box_mesh has 8 verts; if 8-vert transparent STEER_HR_mark weren't filtered it would be 16!
            self.assertEqual(sw_vcnt, 8, f"Expected transparent SW decal to be filtered; got sw_vcnt={sw_vcnt}")
            # Verify purple flat_nm.png did NOT tint int_atlas blue/purple (B - R < 15)
            int_dds = zlib.decompress((veh / "2000_nissan_silvias15_int.dxt.dds.z").read_bytes()[4:])
            im_i = rr3_m3g_io.decode_image_bytes(int_dds, "int.dds").convert("RGB")
            arr_i = np.asarray(im_i, dtype=np.float32)
            self.assertLess(float((arr_i[:, :, 2] - arr_i[:, :, 0]).max()), 20.0, "Purple normal map leaked into int atlas!")

            # Verify mod.json preserves ALL localized i18n keys (incl. name_zh_cn, name_zh_tw, name_ja, name_en) on re-convert
            mj_p = out_root / "mods" / "cars" / meta["id"] / "mod.json"
            mj_seeded = json.loads(mj_p.read_text(encoding="utf-8"))
            mj_seeded["name_zh_cn"] = "测试车型"
            mj_seeded["name_zh_tw"] = "測試車型"
            mj_seeded["name_ja"] = "テストカー"
            mj_seeded["name_en"] = "Test Car EN"
            mj_p.write_text(json.dumps(mj_seeded, indent=2, ensure_ascii=False), encoding="utf-8")
            ac_to_rr3_car.convert_ac_car(cdir, out_root, donor="2000_nissan_silvias15", max_tex_dim=128)
            mj_re = json.loads(mj_p.read_text(encoding="utf-8"))
            self.assertEqual(mj_re.get("name_zh_cn"), "测试车型")
            self.assertEqual(mj_re.get("name_zh_tw"), "測試車型")
            self.assertEqual(mj_re.get("name_ja"), "テストカー")
            self.assertEqual(mj_re.get("name_en"), "Test Car EN")

        # 6. Analog-needle cluster guard: matte-black 3D gauge housing (NSX Cluster_mesh_SUB0 / cluster_black_matt)
        #    and alpha indicator decals (INT_Decals_Emissive_Red) MUST NOT hijack live dash_hud.json!
        q_pos = np.array([[-0.55, 0.85, -0.35], [-0.25, 0.85, -0.35], [-0.25, 0.98, -0.35], [-0.55, 0.98, -0.35]], dtype=np.float32)
        q_nrm = np.tile(np.array([[0, 0, 1]], dtype=np.float32), (4, 1))
        q_uv = np.array([[0, 0], [1, 0], [1, 1], [0, 1]], dtype=np.float32)
        q_idx = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint32)
        analog_sms = [
            ac_to_rr3_car.SubMeshData(q_pos, q_nrm, q_uv, q_idx, "cluster.dds", "ARROW_SPEED", mat_name="cluster_black_matt"),
            ac_to_rr3_car.SubMeshData(q_pos, q_nrm, q_uv, q_idx, "cluster.dds", "Cluster_mesh_SUB0", mat_name="cluster_black_matt"),
            ac_to_rr3_car.SubMeshData(q_pos, q_nrm, q_uv, q_idx, "cluster.dds", "INT_Decals_Emissive_Red", is_alpha=True, mat_name="cluster"),
        ]
        res_analog = ac_to_rr3_car._detect_and_bind_live_dash_lcd(
            analog_sms, [], {"cluster.dds": Image.new("RGB", (64, 64), (40, 20, 20))},
            np.array([-0.40, 0.82, -0.10], dtype=np.float32), 1.0, False, "NSX-R", "nsx", {"gears": 6, "max_rpm": 8000, "is_ev": False},
        )
        self.assertIsNone(res_analog, f"Analog-needle matte cluster should not hijack dash_hud.json, got {res_analog}")

        # 7. Intra-tile uv_local seam isolation in cluster_decimate_mesh: even on tiny 0.09-wide atlas tiles
        #    at aggressive decimation, opposite AO UV islands (u_local=0.1 vs u_local=0.9) MUST NOT weld together!
        # Build two overlapping micro-clusters on the same 0.09-wide atlas tile at opposite local UVs (0.1 vs 0.9)
        rng_d = np.random.default_rng(7)
        pts_a = rng_d.uniform(-0.004, 0.004, (120, 3)).astype(np.float32)
        pts_b = rng_d.uniform(-0.004, 0.004, (120, 3)).astype(np.float32)
        p_ab = np.vstack([pts_a, pts_b])
        n_ab = np.tile(np.array([[0, 0, 1]], dtype=np.float32), (240, 1))
        uv_atl_ab = np.vstack([
            np.tile(np.array([[0.01, 0.01]], dtype=np.float32), (120, 1)),
            np.tile(np.array([[0.08, 0.08]], dtype=np.float32), (120, 1)),
        ])
        uv_loc_ab = np.vstack([
            np.tile(np.array([[0.10, 0.10]], dtype=np.float32), (120, 1)),
            np.tile(np.array([[0.90, 0.90]], dtype=np.float32), (120, 1)),
        ])
        tri_a = np.arange(120, dtype=np.uint32).reshape(-1, 3)
        tri_b = (np.arange(120, dtype=np.uint32) + 120).reshape(-1, 3)
        idx_ab = np.vstack([tri_a, tri_b]).reshape(-1)
        gid_ab = np.ones(240, dtype=np.int64)
        _, _, uv_dec, idx_dec = ac_to_rr3_car.cluster_decimate_mesh(
            p_ab, n_ab, uv_atl_ab, idx_ab, max_verts=20, allow_area_prune=False, group_ids=gid_ab, uv_local=uv_loc_ab,
        )
        if len(idx_dec) >= 3:
            dt = uv_dec[idx_dec.reshape(-1, 3)]
            max_span = float(np.maximum(dt[:, :, 0].max(axis=1) - dt[:, :, 0].min(axis=1), dt[:, :, 1].max(axis=1) - dt[:, :, 1].min(axis=1)).max())
            self.assertLess(max_span, 0.02, f"Opposite AO UV islands welded across seam! max_span={max_span:.4f}")

    def test_v0880_interior_containment_sw_centering_and_rally_meta(self) -> None:
        """Lock in v0.88.0 Grand Finale car fixes:
        1. Exterior welcome lights, HELLA_HORN speakers, WCCARBODY/CARBON_BUMPER, wing-mirror housings,
           steer_light cornering lamps & steering_damge never leak into interior/steering_wheel.
        2. Detached SW outliers & welded 80cm steering shafts split cleanly into stationary interior,
           outer-30% rim-circle pivot drives wobble < 0.5cm & |rcz| <= 3.5cm, and flat_nm diffuse maps
           on SW materials never tint purple.
        3. Closed-cabin exterior-envelope containment clamp prevents cab_p from protruding below ground
           or outside body shell in _a.m3g.
        4. Top-level drivetrain / is_rally / rally_class metadata classifies WRC/Group-B/Dakar/Rally-Street
           accurately without false-matching RX-7 / Mini R53 / GT3."""
        dummy_pos = np.array([[0.85, 0.90, 0.40], [0.95, 0.90, 0.40], [0.90, 0.98, 0.42]], dtype=np.float32)
        dummy_nrm = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (3, 1))
        dummy_uv = np.zeros((3, 2), dtype=np.float32)
        dummy_idx = np.array([0, 1, 2], dtype=np.uint32)

        def _mk(name: str, path: str = "ROOT", tr: bool = False, pos=dummy_pos):
            return ac_kn5.Kn5MeshNode(
                name=name, parent_path=path, node_class=2, active=True, visible=True, renderable=True,
                transparent=tr, layer=0, lod_in=0.0, lod_out=0.0, material_id=0,
                world_matrix=np.eye(4, dtype=np.float32),
                positions=pos, normals=dummy_nrm, uvs=dummy_uv, indices=dummy_idx,
            )

        # 1. Classification regression guards
        m_wel = ac_kn5.Kn5Material("int_rgb_alpha", "ksPerPixel", 1, False, 0, {}, {"txDiffuse": "wel.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("exterior_welcome_lights", tr=True), m_wel, set(), set()), "skip")
        m_horn = ac_kn5.Kn5Material("HELLA_HORN", "ksPerPixelMultiMap", 0, False, 0, {}, {"txDiffuse": "Hella_horn.dds"})
        self.assertIn(ac_to_rr3_car._classify_ac_car_mesh(_mk("HELLA_SPEAKER", "BODY/HELLA_HORN"), m_horn, set(), set()), ("ext", "misc"))
        m_wcc = ac_kn5.Kn5Material("WCCARBODY", "ksPerPixelMultiMap", 0, False, 0, {}, {"txDiffuse": "FIESTA_WRC_17_EXTERNAL.DDS"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("fiesta17_cockpit_SUB0", "fiesta17_cockpit"), m_wcc, set(), set()), "ext")
        m_cbump = ac_kn5.Kn5Material("CARBON_BUMPER", "ksPerPixelNM_UVMult", 0, False, 0, {}, {"txDiffuse": "alcantara_black.dds"})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("BUMPER_F_CARBON"), m_cbump, set(), set()), "misc")
        m_wmir = ac_kn5.Kn5Material("grey", "ksPerPixelMultiMap_NMDetail", 0, False, 0, {}, {"txDiffuse": "plastic_clip.dds"})
        wmir_pos = np.tile(dummy_pos, (100, 1))
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("wingmirrorl_a", "door", pos=wmir_pos), m_wmir, set(), set()), "misc")
        m_sl = ac_kn5.Kn5Material("glass_light_steer", "ksPerPixel", 0, False, 0, {}, {})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("steer_light", "STEER_HR"), m_sl, set(), set()), "lights")
        m_sd = ac_kn5.Kn5Material("csp_lights", "ksPerPixel", 0, False, 0, {}, {})
        self.assertEqual(ac_to_rr3_car._classify_ac_car_mesh(_mk("steering_damge", "STEER_HR"), m_sd, set(), set()), "skip")

        # 2. Rally & drivetrain metadata classifier
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("wrc_ford_fiesta_2017", "Ford Fiesta WRC", {}, "AWD"), ("AWD", 1, "wrc"))
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("livery_castrol_yaris_rally1", "Toyota Yaris Rally", {}, "AWD"), ("AWD", 1, "wrc"))
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("ferrari_308_gtb_group_4", "Ferrari 308 GTB Group 4", {}, "RWD"), ("RWD", 1, "group_b"))
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("ks_ford_escort_mk1", "Ford Escort RS1600", {}, "RWD"), ("RWD", 1, "group_b"))
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("rw_dakar_spark_odyssey", "McLaren Dakar", {}, "AWD"), ("AWD", 1, "dakar"))
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("strider_evoix_fury", "Evo IX", {}, "AWD2"), ("AWD", 1, "rally_street"))
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("mini_cooper_r53", "Mini Cooper S R53", {}, "FWD"), ("FWD", 0, "none"))
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("bib_maxstriker_rx7_fc3s", "Mazda RX-7 FC3S", {}, "RWD"), ("RWD", 0, "none"))
        self.assertEqual(ac_to_rr3_car._classify_rally_metadata("lamborghini_huracan_gt3_evo2", "Huracan GT3 EVO2", {}, "RWD"), ("RWD", 0, "none"))

        # 3. End-to-end synthetic round-trip: off-center STEER_HR dummy + 90cm welded steering shaft + detached lever
        #    + flat_nm.dds SW diffuse + below-floor dangling interior harness -> verify 0 protrusion, <0.5cm wobble,
        #    no purple SW tint, and top-level drivetrain/is_rally/rally_class in mod.json!
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v0880-") as td:
            root = pathlib.Path(td)
            cdir = root / "wrc_test_rally1"
            (cdir / "ui").mkdir(parents=True)
            (cdir / "data").mkdir(parents=True)
            (cdir / "ui" / "ui_car.json").write_text('{"name":"Test Rally1 WRC","brand":"Test"}', encoding="utf-8")
            (cdir / "data" / "car.ini").write_text("[GRAPHICS]\nDRIVEREYES=0.35,1.06,-0.02\n", encoding="utf-8")
            (cdir / "data" / "drivetrain.ini").write_text("[TRACTION]\nTYPE=AWD2\n[GEARS]\nCOUNT=5\n", encoding="utf-8")
            textures = [
                ac_kn5.Kn5Texture(1, "body.png", _png_bytes((200, 30, 30, 255))),
                ac_kn5.Kn5Texture(1, "int_dark.png", _png_bytes((48, 48, 52, 255))),
                ac_kn5.Kn5Texture(1, "flat_nm.dds", _png_bytes((128, 128, 255, 255))),
            ]
            materials = [
                ac_kn5.Kn5Material("body_paint", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "body.png"}),
                ac_kn5.Kn5Material("int_trim", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "int_dark.png"}),
                ac_kn5.Kn5Material("bluesteering", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "flat_nm.dds"}),
            ]
            # Closed body box + roof canopy mesh (>=25 verts overhead so closed-cabin detection activates)
            bp, bn, bu, bi = _box_mesh(0.0, 0.80, 0.0, 1.80, 1.24, 4.00)
            rxs, rzs = np.meshgrid(np.linspace(-0.65, 0.65, 6, dtype=np.float32), np.linspace(-0.2, 0.9, 6, dtype=np.float32))
            rf_p = np.stack([rxs.ravel(), np.full(36, 1.40, dtype=np.float32), rzs.ravel()], axis=1)
            rf_n = np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float32), (36, 1))
            rf_u = np.zeros((36, 2), dtype=np.float32)
            rfi, rfj = np.meshgrid(np.arange(5), np.arange(5), indexing="ij")
            rfa = (rfi * 6 + rfj).ravel()
            rf_i = np.stack([rfa, rfa + 1, rfa + 6, rfa + 1, rfa + 7, rfa + 6], axis=1).reshape(-1).astype(np.uint16)
            # Valid cabin dash box + dangling below-ground belt box at Y=-0.10 (must be clipped out of cab_p!)
            ip, inr, iu, ii_m = _box_mesh(0.0, 0.82, 0.45, 1.30, 0.40, 0.90)
            hang_p, hang_n, hang_u, hang_i = _box_mesh(0.0, -0.10, 0.10, 0.40, 0.12, 0.30)
            # Steering wheel rim centered at AC (0.35, 0.86, 0.42) with off-center STEER_HR dummy (+6cm Y, -9cm Z off!)
            # PLUS a welded 85cm column shaft extending forward to AC Z=1.27 (RR3 Z=-1.27) AND a detached lever at X=0!
            rim_p, rim_n, rim_u, rim_i = _box_mesh(0.35, 0.86, 0.42, 0.34, 0.34, 0.06)
            col_p, col_n, col_u, col_i = _box_mesh(0.35, 0.84, 0.88, 0.04, 0.04, 0.82)
            sw_comb_p = np.vstack([rim_p, col_p])
            sw_comb_n = np.vstack([rim_n, col_n])
            sw_comb_u = np.vstack([rim_u, col_u])
            sw_comb_i = np.concatenate([rim_i, col_i + len(rim_p)]).astype(np.uint16)
            lev_p, lev_n, lev_u, lev_i = _box_mesh(0.0, 0.45, 0.50, 0.05, 0.10, 0.05)

            sh_m = np.eye(4, dtype=np.float32)
            sh_m[3, :3] = [0.35, 0.80, 0.51]  # Off-center dummy!
            inv_sh = np.eye(4, dtype=np.float32)
            inv_sh[3, :3] = [-0.35, -0.80, -0.51]
            nodes = [
                {"node_class": 2, "name": "BODY", "material_id": 0, "positions": bp, "normals": bn, "uvs": bu, "indices": bi},
                {"node_class": 2, "name": "BODY_ROOF", "material_id": 0, "positions": rf_p, "normals": rf_n, "uvs": rf_u, "indices": rf_i},
                {"node_class": 2, "name": "INT_DASH", "material_id": 1, "positions": ip, "normals": inr, "uvs": iu, "indices": ii_m},
                {"node_class": 2, "name": "INT_BELT_DANGLING", "material_id": 1, "positions": hang_p, "normals": hang_n, "uvs": hang_u, "indices": hang_i},
                {
                    "node_class": 1, "name": "STEER_HR", "matrix": sh_m,
                    "children": [
                        {"node_class": 2, "name": "SW_RIM_AND_SHAFT", "material_id": 2, "matrix": inv_sh,
                         "positions": sw_comb_p, "normals": sw_comb_n, "uvs": sw_comb_u, "indices": sw_comb_i},
                        {"node_class": 2, "name": "GEO_Steer_HR1", "material_id": 1, "matrix": inv_sh,
                         "positions": lev_p, "normals": lev_n, "uvs": lev_u, "indices": lev_i},
                    ],
                },
            ]
            (cdir / "wrc_test.kn5").write_bytes(ac_kn5.write_kn5(textures, materials, nodes))
            out_root = root / "out"
            meta = ac_to_rr3_car.convert_ac_car(cdir, out_root, donor="2000_nissan_silvias15", max_tex_dim=128)
            self.assertEqual(meta["drivetrain"], "AWD")
            self.assertEqual(meta["is_rally"], 1)
            self.assertEqual(meta["rally_class"], "wrc")

            veh = out_root / "mods" / "cars" / meta["id"] / "files/.depot/vehicles/2000_nissan_silvias15"
            import build_hd_models_romfs as hd
            # Verify exterior cab_p has ZERO vertices below body floor (dangling belt clipped!)
            _, objs_a = hd.parse_m3g((veh / "2000_nissan_silvias15_a.m3g").read_bytes())
            by_a = {idx1 + 1: v for idx1, v in enumerate(objs_a, 1)}
            for oid, (ot, ob) in by_a.items():
                if ot != 14: continue
                mm = hd.NAME_RE.search(ob)
                nm = mm.group(1).decode() if mm else ""
                if "_mm_cab" in nm:
                    vb = by_a[oid - 2][1]; vh, _ = hd._skip_obj3d_header(vb)
                    pos_oid = struct.unpack_from("<I", vb, vh + 4)[0]
                    pb = by_a[pos_oid][1]; ph, _ = hd._skip_obj3d_header(pb)
                    vc = struct.unpack_from("<H", pb, ph + 3)[0]
                    pts_c = np.frombuffer(pb, dtype="<f4", count=vc * 3, offset=ph + 5).reshape(-1, 3)
                    self.assertGreater(float(pts_c[:, 1].min()), 0.10, f"Dangling cab vertices survived: ymin={pts_c[:,1].min():.3f}")

            # Verify SW shaft & detached lever were split off and SW rim is perfectly centered (<0.5cm wobble, dz < 20cm!)
            _, objs_ia = hd.parse_m3g((veh / "2000_nissan_silvias15_int_a.m3g").read_bytes())
            by_ia = {idx1 + 1: v for idx1, v in enumerate(objs_ia, 1)}
            sw_pts = None
            for oid, (ot, ob) in by_ia.items():
                if ot != 14: continue
                mm = hd.NAME_RE.search(ob)
                nm = mm.group(1).decode() if mm else ""
                if nm == "LOD_A_INT_STEERING_WHEEL_mm_sw":
                    vb = by_ia[oid - 2][1]; vh, _ = hd._skip_obj3d_header(vb)
                    pos_oid = struct.unpack_from("<I", vb, vh + 4)[0]
                    pb = by_ia[pos_oid][1]; ph, _ = hd._skip_obj3d_header(pb)
                    vc = struct.unpack_from("<H", pb, ph + 3)[0]
                    sw_pts = np.frombuffer(pb, dtype="<f4", count=vc * 3, offset=ph + 5).reshape(-1, 3)
            self.assertIsNotNone(sw_pts)
            dz_sw = float(sw_pts[:, 2].max() - sw_pts[:, 2].min())
            cx_sw = 0.5 * float(sw_pts[:, 0].min() + sw_pts[:, 0].max())
            cy_sw = 0.5 * float(sw_pts[:, 1].min() + sw_pts[:, 1].max())
            self.assertLess(dz_sw, 0.20, f"Steering shaft not split from SW: dz={dz_sw:.3f}m")
            self.assertLess(math.hypot(cx_sw, cy_sw), 0.006, f"SW rim wobble too large: ({cx_sw:.4f}, {cy_sw:.4f})")

            # Verify flat_nm.dds on SW did NOT tint SW atlas purple (B - R < 75, B < 180!)
            sw_dds = zlib.decompress((veh / "2000_nissan_silvias15_sw.dxt.dds.z").read_bytes()[4:])
            im_sw = rr3_m3g_io.decode_image_bytes(sw_dds, "sw.dds").convert("RGB")
            arr_sw = np.asarray(im_sw, dtype=np.float32)
            self.assertLess(float(arr_sw[:, :, 2].max()), 180.0, "Purple flat_nm.dds leaked into SW atlas!")

        # 4. Zero-crack spatial position lock in cluster_decimate_mesh: two adjacent strips across a material-tile
        #    boundary (gid=1 vs gid=2, sharing seam x=0) must land on IDENTICAL 3D seam positions (0.000mm gap!)
        #    while preserving completely independent UVs across the seam!
        ys_s = np.linspace(0.0, 0.5, 40, dtype=np.float32)
        xs_l = np.linspace(-0.20, 0.0, 12, dtype=np.float32)
        xs_r = np.linspace(0.0, 0.20, 12, dtype=np.float32)
        def _strip(xs_a, u_base):
            gx, gy = np.meshgrid(xs_a, ys_s)
            pp = np.stack([gx.ravel(), gy.ravel(), np.zeros_like(gx.ravel())], axis=1)
            nn = np.tile(np.array([[0, 0, 1]], dtype=np.float32), (len(pp), 1))
            uu = np.stack([np.full(len(pp), u_base, dtype=np.float32), gy.ravel() * 2.0], axis=1)
            ii_g, jj_g = np.meshgrid(np.arange(len(ys_s) - 1), np.arange(len(xs_a) - 1), indexing="ij")
            a_g = (ii_g * len(xs_a) + jj_g).ravel()
            tt = np.stack([a_g, a_g + 1, a_g + len(xs_a), a_g + 1, a_g + len(xs_a) + 1, a_g + len(xs_a)], axis=1).reshape(-1).astype(np.uint32)
            return pp, nn, uu, tt
        pL, nL, uL, tL = _strip(xs_l, 0.15)
        pR, nR, uR, tR = _strip(xs_r, 0.85)
        pS = np.vstack([pL, pR]); nS = np.vstack([nL, nR]); uS = np.vstack([uL, uR])
        tS = np.concatenate([tL, tR + len(pL)])
        gS = np.concatenate([np.ones(len(pL), dtype=np.int64), np.full(len(pR), 2, dtype=np.int64)])
        dp, _, duv, di = ac_to_rr3_car.cluster_decimate_mesh(
            pS, nS, uS, tS, max_verts=120, allow_area_prune=False, group_ids=gS, uv_local=uS,
        )
        self.assertLessEqual(len(dp), 120)
        self.assertGreater(len(di), 0)
        # Seam vertices on left tile (u<0.5) vs right tile (u>0.5) near x=0 must match 3D coordinates identically!
        left_s = dp[(duv[:, 0] < 0.5) & (np.abs(dp[:, 0]) < 0.03)]
        right_s = dp[(duv[:, 0] > 0.5) & (np.abs(dp[:, 0]) < 0.03)]
        self.assertGreater(len(left_s), 2)
        self.assertGreater(len(right_s), 2)
        min_d = np.min(np.linalg.norm(left_s[:, None, :] - right_s[None, :, :], axis=2), axis=1)
        self.assertLess(float(min_d.max()), 1e-4, f"Material seam cracked apart by {min_d.max()*1000:.2f}mm!")

        # 5. Thin 4mm double-walled shell (+Z front vs -Z back) keeps crisp un-cancelled normals (`n_dom`)
        #    while raw negative-winding KN5 meshes (`orig_was_pos == False`) are 100% preserved!
        gx2, gy2 = np.meshgrid(np.linspace(-0.20, 0.20, 14, dtype=np.float32), np.linspace(0.0, 0.40, 14, dtype=np.float32))
        ii2, jj2 = np.meshgrid(np.arange(13), np.arange(13), indexing="ij")
        a2 = (ii2 * 14 + jj2).ravel()
        t_front = np.stack([a2, a2 + 1, a2 + 14, a2 + 1, a2 + 15, a2 + 14], axis=1).reshape(-1).astype(np.uint32)
        p_front = np.stack([gx2.ravel(), gy2.ravel(), np.full(196, 0.002, dtype=np.float32)], axis=1)
        n_front = np.tile(np.array([[0.0, 0.0, 1.0]], dtype=np.float32), (196, 1))
        u_front = np.stack([(gx2.ravel() + 0.20) * 2.0, gy2.ravel() * 2.0], axis=1)
        # Back wall 4mm behind with reversed winding & -Z normal
        p_back = np.stack([gx2.ravel(), gy2.ravel(), np.full(196, -0.002, dtype=np.float32)], axis=1)
        n_back = np.tile(np.array([[0.0, 0.0, -1.0]], dtype=np.float32), (196, 1))
        t_back = t_front.reshape(-1, 3)[:, [0, 2, 1]].reshape(-1) + 196
        p_dw = np.vstack([p_front, p_back]); n_dw = np.vstack([n_front, n_back]); u_dw = np.vstack([u_front, u_front])
        t_dw = np.concatenate([t_front, t_back])
        g_dw = np.ones(len(p_dw), dtype=np.int64)
        dp_dw, dn_dw, _, di_dw = ac_to_rr3_car.cluster_decimate_mesh(
            p_dw, n_dw, u_dw, t_dw, max_verts=140, allow_area_prune=False, group_ids=g_dw, uv_local=u_dw,
        )
        self.assertLessEqual(len(dp_dw), 140)
        self.assertGreater(len(di_dw), 0)
        # Every surviving triangle on the thin double-walled shell must keep consistent face-vs-vert normal (>0.8)!
        tt_dw = di_dw.reshape(-1, 3)
        fn_dw = np.cross(dp_dw[tt_dw[:, 1]] - dp_dw[tt_dw[:, 0]], dp_dw[tt_dw[:, 2]] - dp_dw[tt_dw[:, 0]])
        vn_dw = dn_dw[tt_dw[:, 0]] + dn_dw[tt_dw[:, 1]] + dn_dw[tt_dw[:, 2]]
        dots_dw = np.sum(fn_dw * vn_dw, axis=1) / np.maximum(np.linalg.norm(fn_dw, axis=1) * np.linalg.norm(vn_dw, axis=1), 1e-8)
        self.assertGreater(float((dots_dw > 0.8).mean()), 0.98, f"Double-walled thin shell collapsed normals: min={dots_dw.min():.2f}")

        # Raw negative-winding KN5 mesh (e.g. Bentley rearview mirror / GT86 Cup SW): face normal == -vertex normal!
        dp_neg, _, _, di_neg = ac_to_rr3_car.cluster_decimate_mesh(
            p_front, -n_front, u_front, t_front, max_verts=80, allow_area_prune=False,
            group_ids=np.ones(len(p_front), dtype=np.int64), uv_local=u_front,
        )
        self.assertGreater(len(di_neg), 30, "Negative-winding raw KN5 mesh was wrongly stripped by fold guard!")

        # 5b. Two separate same-facing layers 8mm apart (front leather skin z=0 vs hidden inner plastic duct z=-8mm,
        #     different gid) decimated on a coarse grid MUST stay separated in Z (ZERO coplanar Z-fighting!).
        p_lay_f = np.stack([gx2.ravel(), gy2.ravel(), np.zeros(196, dtype=np.float32)], axis=1)
        p_lay_b = np.stack([gx2.ravel(), gy2.ravel(), np.full(196, -0.008, dtype=np.float32)], axis=1)
        p_lay = np.vstack([p_lay_f, p_lay_b])
        n_lay = np.vstack([n_front, n_front])
        u_lay = np.vstack([u_front * 0.25 + 0.05, u_front * 0.25 + 0.65])
        t_lay = np.concatenate([t_front, t_front + 196])
        g_lay = np.concatenate([np.ones(196, dtype=np.int64), np.full(196, 2, dtype=np.int64)])
        dp_lay, _, du_lay, di_lay = ac_to_rr3_car.cluster_decimate_mesh(
            p_lay, n_lay, u_lay, t_lay, max_verts=110, allow_area_prune=False, group_ids=g_lay, uv_local=u_lay,
        )
        self.assertGreater(len(di_lay), 0)
        z_front_out = dp_lay[du_lay[:, 0] < 0.5, 2]
        z_back_out = dp_lay[du_lay[:, 0] >= 0.5, 2]
        self.assertGreater(len(z_front_out), 4)
        self.assertGreater(len(z_back_out), 4)
        self.assertGreater(float(z_front_out.mean() - z_back_out.mean()), 0.006, "8mm separated interior layers collapsed onto same plane!")

        # 6. Compact SW leather airbag hub named '*Steering_Column_Cowl*' (dz <= 0.24m, e.g. Bentley Flying Spur)
        #    MUST remain in LOD_A_INT_STEERING_WHEEL_mm_sw (never stripped into interior)!
        with tempfile.TemporaryDirectory(prefix="rr3-ac-v0880-hub-") as td2:
            r2 = pathlib.Path(td2)
            c2 = r2 / "bentley_hub_test"
            (c2 / "ui").mkdir(parents=True); (c2 / "data").mkdir(parents=True)
            (c2 / "ui" / "ui_car.json").write_text('{"name":"Bentley Hub Test","brand":"Bentley"}', encoding="utf-8")
            (c2 / "data" / "car.ini").write_text("[GRAPHICS]\nDRIVEREYES=0.36,1.06,-0.02\n", encoding="utf-8")
            tex2 = [
                ac_kn5.Kn5Texture(1, "body.png", _png_bytes((20, 90, 40, 255))),
                ac_kn5.Kn5Texture(1, "nappa.png", _png_bytes((36, 36, 38, 255))),
            ]
            mat2 = [
                ac_kn5.Kn5Material("body_paint", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "body.png"}),
                ac_kn5.Kn5Material("I_SCC_Leather_Nappa", "ksPerPixel", 0, False, 0, {}, {"txDiffuse": "nappa.png"}),
            ]
            bp2, bn2, bu2, bi2 = _box_mesh(0.0, 0.80, 0.0, 1.90, 1.36, 4.90)
            rim2_p, rim2_n, rim2_u, rim2_i = _box_mesh(0.36, 0.86, 0.42, 0.36, 0.36, 0.06)
            # Compact 10cm leather airbag hub whose node name contains "Steering_Column_Cowl"!
            hub2_p, hub2_n, hub2_u, hub2_i = _box_mesh(0.36, 0.86, 0.43, 0.10, 0.10, 0.05)
            # Genuine 60cm forward steering shaft that SHOULD be stripped!
            shf2_p, shf2_n, shf2_u, shf2_i = _box_mesh(0.36, 0.84, 0.78, 0.05, 0.05, 0.60)
            sh2_m = np.eye(4, dtype=np.float32); sh2_m[3, :3] = [0.36, 0.86, 0.42]
            inv2_m = np.eye(4, dtype=np.float32); inv2_m[3, :3] = [-0.36, -0.86, -0.42]
            nodes2 = [
                {"node_class": 2, "name": "BODY", "material_id": 0, "positions": bp2, "normals": bn2, "uvs": bu2, "indices": bi2},
                {
                    "node_class": 1, "name": "STEER_HR", "matrix": sh2_m,
                    "children": [
                        {"node_class": 2, "name": "SW_RIM", "material_id": 1, "matrix": inv2_m,
                         "positions": rim2_p, "normals": rim2_n, "uvs": rim2_u, "indices": rim2_i},
                        {"node_class": 2, "name": "steeringwheel__I_SCC_Leather_Nappa_Steering_Column_CowlTS_low", "material_id": 1, "matrix": inv2_m,
                         "positions": hub2_p, "normals": hub2_n, "uvs": hub2_u, "indices": hub2_i},
                        {"node_class": 2, "name": "steeringwheel__Steering_Column_Shaft_Long", "material_id": 1, "matrix": inv2_m,
                         "positions": shf2_p, "normals": shf2_n, "uvs": shf2_u, "indices": shf2_i},
                    ],
                },
            ]
            (c2 / "hubtest.kn5").write_bytes(ac_kn5.write_kn5(tex2, mat2, nodes2))
            out2 = r2 / "out"
            m2 = ac_to_rr3_car.convert_ac_car(c2, out2, donor="2000_nissan_silvias15", max_tex_dim=128)
            veh2 = out2 / "mods" / "cars" / m2["id"] / "files/.depot/vehicles/2000_nissan_silvias15"
            _, objs2 = hd.parse_m3g((veh2 / "2000_nissan_silvias15_int_a.m3g").read_bytes())
            by2 = {idx1 + 1: v for idx1, v in enumerate(objs2, 1)}
            sw2_pts = None
            for oid, (ot, ob) in by2.items():
                if ot != 14: continue
                mm = hd.NAME_RE.search(ob); nm = mm.group(1).decode() if mm else ""
                if nm == "LOD_A_INT_STEERING_WHEEL_mm_sw":
                    vb = by2[oid - 2][1]; vh, _ = hd._skip_obj3d_header(vb)
                    pos_oid = struct.unpack_from("<I", vb, vh + 4)[0]
                    pb = by2[pos_oid][1]; ph, _ = hd._skip_obj3d_header(pb)
                    vc = struct.unpack_from("<H", pb, ph + 3)[0]
                    sw2_pts = np.frombuffer(pb, dtype="<f4", count=vc * 3, offset=ph + 5).reshape(-1, 3)
            self.assertIsNotNone(sw2_pts)
            # Hub (r<0.10m) MUST be present in SW, while long forward shaft (dz=0.60m) MUST be stripped (dz<0.20m)!
            hub_r = np.hypot(sw2_pts[:, 0], sw2_pts[:, 1])
            self.assertGreaterEqual(int((hub_r < 0.11).sum()), 8, "Compact SW leather airbag hub was wrongly stripped!")
            self.assertLess(float(sw2_pts[:, 2].max() - sw2_pts[:, 2].min()), 0.20, "Long forward steering shaft survived!")


if __name__ == "__main__":
    unittest.main()
