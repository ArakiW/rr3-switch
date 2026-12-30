#!/usr/bin/env python3
"""Unit & geometry invariant tests for RR3 Switch HD 3D Models (.m3g PN-Triangle subdivision)."""

import pathlib
import struct
import sys
import unittest

import numpy as np

REPO = pathlib.Path(__file__).resolve().parents[2]
TOOLS = REPO / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import build_hd_models_romfs as hd  # noqa: E402


class HdModelsContractTest(unittest.TestCase):
    def test_mesh_selection_filters(self):
        # Must subdivide hero LOD-A exterior, bonnet-cam, wheels, tires, brakes & cockpit
        for name in (
            "LOD_A_BODY_mm_ext",
            "LOD_A_HOOD_mm_ext",
            "LOD_A_BONNETCAM_BODY_mm_ext",
            "LOD_A_BONNETCAM_HOOD_mm_ext",
            "LOD_A_TYRE_mm_tyre",
            "LOD_A_WHEEL_mm_wheel",
            "LOD_A_ROTOR_mm_rotor",
            "LOD_A_GLASS_FRONT_mm_windows",
            "LOD_A_INT_STEERING_WHEEL_mm_sw",
            "LOD_A_INT_INTERIOR_mm_int",
        ):
            self.assertTrue(hd.should_subdivide_mesh(name, False), f"Expected subdivide: {name}")

        # Must skip distant LODs, damage swaps, radial blurs, glows, needles, LEDs & flappy nets
        for name in (
            "LOD_B_WHEEL_mm_wheel",
            "LOD_C_TYRE_mm_tyre",
            "LOD_A_HOOD_DAMAGE_mm_ext",
            "LOD_A_GLASS_BROKEN_REAR_mm_windows_shattered",
            "LOD_A_WHEEL_BLUR_mm_wheel_blur",
            "LOD_A_LIT_HEADLIGHT_GLOW_LEFT_mm_headlight_glow",
            "LOD_A_INT_NEEDLE_RPM_mm_int",
            "LOD_A_INT_LED_EMISSIVE_mm_int",
            "LOD_A_INT_MIRROR_GLASS_LEFT_mm_int",
            "LOD_A_WINDOW_NET_mm_misc",
            "LOD_A_FLAPPY_NET_mm_misc",
        ):
            self.assertFalse(hd.should_subdivide_mesh(name, False), f"Expected skip: {name}")

    def test_real_m3g_roundtrip_watertight_and_vbo_cap(self):
        sample_dir = hd.DEPOT_VEHICLES / "2013_astonmartin_db9"
        if not sample_dir.is_dir():
            self.skipTest("Unpacked depot vehicles directory not present on host")

        for fn, is_int in (
            ("2013_astonmartin_db9_a.m3g", False),
            ("2013_astonmartin_db9_shared.m3g", False),
            ("2013_astonmartin_db9_int_a.m3g", True),
        ):
            raw = (sample_dir / fn).read_bytes()
            hb, objs = hd.parse_m3g(raw)
            rt = hd.serialize_m3g(hb, objs)
            self.assertEqual(rt, raw, f"Bit-exact M3G round-trip failed for {fn}")

            sub, st = hd.subdivide_m3g_bytes(raw, is_interior_file=is_int)
            self.assertGreater(st["subdivided_meshes"], 0)
            self.assertEqual(st["tris_after"], st["tris_before"] * 4)
            self.assertGreater(st["curved_edges"], 1000)
            self.assertGreater(st["linear_edges"], 1000)

            hb2, objs2 = hd.parse_m3g(sub)
            self.assertEqual(len(objs2), len(objs))
            tot_sz, approx_sz = struct.unpack_from("<II", hb2, 3)
            self.assertEqual(tot_sz, len(sub))
            self.assertEqual(approx_sz, len(sub))

            # Verify every VA in subdivided file is NaN-free, finite, and <= 32,000 verts (RR3 0x8000 VBO cap)
            for otype, body in objs2:
                if otype == 20:
                    h, _ = hd._skip_obj3d_header(body)
                    csz, ccnt, enc = struct.unpack_from("<BBB", body, h)
                    vcnt = struct.unpack_from("<H", body, h + 3)[0]
                    self.assertLessEqual(vcnt, hd.MAX_SUBMESH_VERTS)
                    if csz == 4 and ccnt == 3 and enc == 0:
                        arr = np.frombuffer(body, dtype="<f4", count=vcnt * 3, offset=h + 5)
                        self.assertTrue(np.all(np.isfinite(arr)), f"Non-finite vertex pos in {fn}")

        # Anti-regression: Silvia S15 long flat side-skirt chord must never balloon (>8.6 mm)
        silvia = hd.DEPOT_VEHICLES / "2000_nissan_silvias15" / "2000_nissan_silvias15_a.m3g"
        if silvia.is_file():
            raw_s = silvia.read_bytes()
            _, o1 = hd.parse_m3g(raw_s)
            sub_s, _ = hd.subdivide_m3g_bytes(raw_s)
            _, o2 = hd.parse_m3g(sub_s)
            by1 = {i + 2: o for i, o in enumerate(o1)}
            by2 = {i + 2: o for i, o in enumerate(o2)}
            for oid, (ot, b) in by1.items():
                if ot != 14:
                    continue
                mm = hd.NAME_RE.search(b)
                name = mm.group(1).decode() if mm else ""
                if not hd.should_subdivide_mesh(name, False):
                    continue
                info = hd._extract_mesh_info(oid, b, by1)
                if not info:
                    continue
                pos_scale = float(info["space_key"][0])
                b2 = by2[info["pos_ref"]][1]
                h2, _ = hd._skip_obj3d_header(b2)
                p2 = np.frombuffer(b2, dtype="<f4", count=info["new_vcnt"] * 3, offset=h2 + 5).reshape(-1, 3)
                ea = (info["uniq_edges"] >> 32).astype(np.int32)
                eb = (info["uniq_edges"] & 0xFFFFFFFF).astype(np.int32)
                lin = 0.5 * (info["pos"][ea] + info["pos"][eb])
                dev_m = np.linalg.norm(p2[info["vcnt"] :] - lin, axis=1) * pos_scale
                self.assertLessEqual(float(dev_m.max()), hd.MAX_ABS_DEV_M + 1e-4)

                # Anti-dent invariant: midpoint normals must strictly follow monotonic
                # spherical linear interpolation (<= 0.15 deg Q3.12 rounding floor; no
                # quadratic PN normal overshoot that makes car panels look crashed/dented).
                nb2 = by2[info["norm_ref"]][1]
                nh2, _ = hd._skip_obj3d_header(nb2)
                n2 = np.frombuffer(nb2, dtype="<i2", count=info["new_vcnt"] * 3, offset=nh2 + 5).reshape(-1, 3).astype(np.float32)
                n2 /= np.maximum(np.linalg.norm(n2, axis=1, keepdims=True), 1e-6)
                n1 = info["norm_i16"].astype(np.float32)
                n1 /= np.maximum(np.linalg.norm(n1, axis=1, keepdims=True), 1e-6)
                n_lin = n1[ea] + n1[eb]
                n_lin /= np.maximum(np.linalg.norm(n_lin, axis=1, keepdims=True), 1e-6)
                ang_deg = np.degrees(np.arccos(np.clip(np.sum(n2[info["vcnt"] :] * n_lin, axis=1), -1.0, 1.0)))
                self.assertLessEqual(float(ang_deg.max()), 0.15)

    def test_vfs_mount_contract_in_guest_filesystem(self):
        fs_cpp = (REPO / "native-switch" / "source" / "guest_filesystem.cpp").read_text(encoding="utf-8")
        fs_hpp = (REPO / "native-switch" / "include" / "rr3" / "guest_filesystem.hpp").read_text(encoding="utf-8")
        for token in (
            "hd-models.romfs",
            "hd-models-1.romfs",
            "hd-models-2.romfs",
            "hd-models-3.romfs",
            "tryWriteHdModelPath(",
            "hd-models-pack",
            "bool hdModelsPackMounted()",
        ):
            self.assertIn(token, fs_cpp)
        self.assertIn("bool hdModelsPackMounted();", fs_hpp)


if __name__ == "__main__":
    unittest.main()
