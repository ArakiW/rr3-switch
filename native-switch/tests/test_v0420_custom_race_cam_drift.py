"""v0.42.0 Contract Tests:
  - Complete Custom Race (11 safe modes, Drafting Tweakables, Opponent Car Roster, Elimination NULL-event guard)
  - NFS 2015 Dynamic Drift Chase Camera (RaceCamera::BuildMatrix pre-seal hook + trampoline + save/restore)
  - RWD Drift Physics Optimization (CarPerformance +0x534..+0x54C overrides + clean restore)
  - YU7 GT WeChat QR ad filter + HyperVision PHUD live dash detection + exact CarPhysicsBody speed
  - Lazy crash file creation (zero stale status=armed crash files on normal HOME->X exit)
"""
from __future__ import annotations

import pathlib
import struct
import sys
import unittest

REPO = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))


class TestV0420CustomRaceCamDrift(unittest.TestCase):
    def test_librealracing3_v0420_patch_sites_and_cave_pinned(self):
        so_path = REPO / "reverse" / "native" / "arm64" / "libRealRacing3.so"
        if not so_path.is_file():
            self.skipTest("libRealRacing3.so not present")
        data = so_path.read_bytes()
        # Cave 0x00987700..0x0098771F must be all zero in stock binary
        self.assertTrue(all(b == 0 for b in data[0x00987700:0x00987720]))
        # 0x00FF919C: ldr w4, [x23] (0xB94002E4)
        self.assertEqual(struct.unpack_from("<I", data, 0x00FF919C)[0], 0xB94002E4)
        # 0x01342CE8: bl #0x1341974 (0x97FFFB23)
        self.assertEqual(struct.unpack_from("<I", data, 0x01342CE8)[0], 0x97FFFB23)

    def test_multi_dso_linker_preseal_hooks_and_cave(self):
        src = (REPO / "native-switch" / "source" / "multi_dso_linker.cpp").read_text("utf-8")
        self.assertIn("0x00987700ULL", src)
        self.assertIn("custom-elim-null-event-guard", src)
        self.assertIn("chase-cam-buildmatrix-trampoline", src)
        self.assertIn("chase-cam-hook-preseal", src)
        self.assertIn("kChaseTrampolineLitVa = 0x00987718ULL", src)
        self.assertNotIn("containsVirtualRange", src)

    def test_timetrial_mode_v0420_invariants(self):
        src = (REPO / "native-switch" / "source" / "timetrial_mode.cpp").read_text("utf-8")
        # Exact CarPhysicsBody velocity unit (117 units == 1.0 mph)
        self.assertIn("kCarPhysicsBodyPtrOff = 0x288ULL", src)
        self.assertIn("kPhysFwdVelOff = 0x154ULL", src)
        self.assertIn("kPhysLatVelOff = 0x15CULL", src)
        self.assertIn("kPhysUnitsPerMph = 117.0f", src)
        # Drafting Tweakables IDs
        for tok in ("kTweakIdSlipstreaming = 234", "kTweakIdSlipstreamingAllModes = 235",
                    "kTweakIdNascarSlipstream = 650", "kTweakIdNascarBlueHud = 664"):
            self.assertIn(tok, src)
        # Drift physics CarDesc offsets (NEVER perf+0x538..0x550 std::vector pointers!)
        for tok in ("kCarDescOversteerOff = 0x608ULL",
                    "kCarDescOversteerBrkOff = 0x60CULL",
                    "kCarDescSideForceOff = 0x610ULL"):
            self.assertIn(tok, src)
        self.assertNotIn("kCarPerfOversteerOff = 0x544ULL", src)
        # NFS19 Chase Cam hook strictly gated on CAM_VIEW_BEHIND (0) and restores stock fields
        self.assertIn("hookedRaceCameraBuildMatrix", src)
        self.assertIn("if (view != 0)", src)
        self.assertIn("*pFov = origFov;", src)
        # Zero std::mutex
        self.assertNotIn("std::mutex", src)

    def test_lazy_crash_file_creation_in_recovery_guard(self):
        src = (REPO / "native-switch" / "source" / "recovery_guard.cpp").read_text("utf-8")
        self.assertNotIn("FsFile g_crashFile", src)
        self.assertNotIn("#include <mutex>", src)
        self.assertIn("purgeStaleArmedCrashFiles", src)

    def test_switch_platform_v0420_config_keys_and_aliases(self):
        hdr = (REPO / "native-switch" / "include" / "rr3" / "switch_platform.hpp").read_text("utf-8")
        for tok in ("ChaseCamStyle", "DriftPhysicsMode", "kCustomRaceModeCount = 11",
                    "chase_cam", "chase_cam_style", "drift_physics",
                    "street_drift", "pro_drift",
                    "custom_race_drafting", "custom_race_opp_preset", "custom_race_opp_ids"):
            self.assertIn(tok, hdr)

    def test_ac_car_converter_qr_ad_filter_and_phud(self):
        import types
        import ac_to_rr3_car as conv
        mk_node = lambda name, path="COCKPIT_HR": types.SimpleNamespace(
            name=name, parent_path=path, transparent=False, is_transparent=False, vertices=[],
        )
        mk_mat = lambda name, tex: types.SimpleNamespace(
            name=name, shader="ksPerPixel", diffuse_texture=tex, blend_mode=0,
            alpha_tested=False, props={},
        )
        # Verify WeChat QR charm mesh/texture is unconditionally skipped!
        self.assertEqual(
            conv._classify_ac_car_mesh(mk_node("Plane001"), mk_mat("qrcode_mat", "二维码.png"), set(), set()),
            "skip",
        )
        self.assertEqual(
            conv._classify_ac_car_mesh(mk_node("guajian_card"), mk_mat("ad_mat", "wechat_qr.dds"), set(), set()),
            "skip",
        )
        # Verify legitimate driver PHUD screen ("D2") is NOT skipped
        self.assertNotEqual(
            conv._classify_ac_car_mesh(mk_node("D2"), mk_mat("D2", "007.dds"), set(), set()),
            "skip",
        )

    def test_version_alignment_at_least_0_42_0(self):
        import re
        ver = (REPO / "native-switch" / "include" / "rr3" / "version.hpp").read_text("utf-8")
        mk = (REPO / "native-switch" / "Makefile").read_text("utf-8")
        nmeta = (REPO / "native-switch" / "rr3.nmeta").read_text("utf-8")
        m_ver = re.search(r'#define RR3_PORT_VERSION "(\d+)\.(\d+)\.(\d+)"', ver)
        self.assertIsNotNone(m_ver)
        v_str = f"{m_ver.group(1)}.{m_ver.group(2)}.{m_ver.group(3)}"
        v_tup = tuple(int(m_ver.group(i)) for i in (1, 2, 3))
        self.assertGreaterEqual(v_tup, (0, 42, 0))
        self.assertIn(f"APP_VERSION := {v_str}", mk)
        self.assertIn(f"<DisplayVersion>{v_str}</DisplayVersion>", nmeta)

    def test_nfs19_sliders_apm_boost_depth_gate_and_conf_example(self):
        hdr = (REPO / "native-switch" / "include" / "rr3" / "switch_platform.hpp").read_text("utf-8")
        for tok in ("nfs_cam_dist", "nfs_cam_height", "nfs_cam_fov", "nfs_cam_swing", "nfs_cam_roll",
                    "resetNfsCamTuning", "applyHandheldSmoothVisualsPreset"):
            self.assertIn(tok, hdr)
        conf_ex = (REPO / "native-switch" / "card" / "rr3-switch.conf.example").read_text("utf-8")
        for tok in ("nfs_cam_dist", "nfs_cam_height", "nfs_cam_fov", "nfs_cam_swing", "nfs_cam_roll"):
            self.assertIn(tok, conf_ex)
        sp_cpp = (REPO / "native-switch" / "source" / "switch_platform.cpp").read_text("utf-8")
        sp_code = "\n".join(line.split("//", 1)[0] for line in sp_cpp.splitlines())
        self.assertNotIn("apmSetPerformanceConfiguration", sp_code)
        self.assertNotIn("ApmCpuBoostMode_FastLoad", sp_code)
        gvp = (REPO / "native-switch" / "source" / "guest_view_probe.cpp").read_text("utf-8")
        self.assertIn("needSceneDepth", gvp)
        cas = (REPO / "native-switch" / "source" / "gfx" / "cas_sharpen.cpp").read_text("utf-8")
        self.assertIn("if (isEdge > 0.5)", cas)
        self.assertNotIn("return;", cas.split("kFxaaFragSrc")[1].split("kBrightFragSrc")[0])

    def test_ac_pvs_optimizer_host_cpp_on_real_nanamagari(self):
        import shutil
        import subprocess
        import tempfile
        import numpy as np

        gpp = shutil.which("g++")
        if gpp is None:
            self.skipTest("host g++ not available")
        track_root = pathlib.Path(
            r"E:\Eden\user\sdmc\switch\rr3-native-rehost\mods\tracks\idas8nanamagari_layout_arcadedh"
            r"\files\.depot\Tracks\Brands_Hatch\processed\high"
        )
        m3g_path = track_root / "hatch.m3g"
        pvs_path = track_root / "hatch.pvs"
        if not (m3g_path.is_file() and pvs_path.is_file()):
            self.skipTest("nanamagari track assets not present")

        with tempfile.TemporaryDirectory() as td:
            td_p = pathlib.Path(td)
            driver_cpp = td_p / "driver.cpp"
            out_pvs = td_p / "opt.pvs"
            exe = td_p / "pvs_opt_test.exe"
            driver_cpp.write_text(r'''
#include "rr3/ac_pvs_optimizer.hpp"
#include <cstdio>
#include <fstream>
#include <vector>
int main(int argc, char** argv) {
    auto readAll = [](const char* p) {
        std::ifstream f(p, std::ios::binary);
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
    };
    auto m3g = readAll(argv[1]);
    auto pvs = readAll(argv[2]);
    std::vector<uint8_t> out;
    rr3::ac_pvs::AcPvsOptStats st{};
    if (!rr3::ac_pvs::buildAcTrackPvsBytes(m3g.data(), m3g.size(), pvs.data(), pvs.size(), out, &st)) {
        std::fprintf(stderr, "optimize failed\n");
        return 2;
    }
    std::printf("rebuilt=%d meshes=%u cells=%u->%u ents=%u->%u bytes=%u->%u cs=%.1f->%.1f mask=%.2f->%.2f sc48=%.1f->%.1f\n",
                st.rebuilt ? 1 : 0, st.meshCount, st.origCells, st.newCells,
                st.origEntries, st.newEntries, st.origBytes, st.newBytes,
                st.origCellSize, st.newCellSize, st.origMaskBitsAvg, st.newMaskBitsAvg,
                st.origPctScGe48, st.newPctScGe48);
    std::ofstream of(argv[3], std::ios::binary);
    of.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return 0;
}
''', "utf-8")
            cmd = [
                gpp, "-std=c++20", "-O2",
                f"-I{REPO / 'native-switch' / 'include'}",
                str(driver_cpp),
                str(REPO / "native-switch" / "source" / "ac_pvs_optimizer.cpp"),
                "-lz", "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0 and "zlib.h" in (r.stderr or ""):
                self.skipTest("host zlib.h not installed")
            self.assertEqual(r.returncode, 0, f"g++ failed:\n{r.stderr}")
            run_r = subprocess.run([str(exe), str(m3g_path), str(pvs_path), str(out_pvs)],
                                   capture_output=True, text=True)
            self.assertEqual(run_r.returncode, 0, f"driver failed:\n{run_r.stderr}\n{run_r.stdout}")
            data = out_pvs.read_bytes()
            magic, ver, cs, ncells, offA, offB, offC, offS2 = struct.unpack_from("<IIfIIIII", data, 0)
            self.assertEqual((magic, ver), (0x0FF1C1A1, 2))
            self.assertLessEqual(ncells, 900)
            self.assertLessEqual(len(data), 1_800_000)
            ranges = np.frombuffer(data, dtype="<u4", offset=offB, count=ncells * 2).reshape(ncells, 2)
            entries = np.frombuffer(
                data, dtype=np.dtype([("mid", "<u4"), ("mask", "<u2"), ("val", "<u2")]),
                offset=offC, count=(offS2 - offC) // 8,
            )
            self.assertEqual(int(entries["mid"].max()) + 1, 173)
            mask_u8 = np.unpackbits(np.ascontiguousarray(entries["mask"]).view(np.uint8)).reshape(-1, 16)
            mean_mask_bits = float(mask_u8.sum(axis=1).mean())
            pct_ge48 = 100.0 * float((entries["val"] >= 48).mean())
            self.assertLess(mean_mask_bits, 8.0)
            self.assertLess(pct_ge48, 30.0)
            for ci in range(ncells):
                cnt_c, st_c = int(ranges[ci, 0]), int(ranges[ci, 1])
                vals_c = entries["val"][st_c : st_c + cnt_c]
                self.assertTrue(bool(np.all(vals_c[:-1] >= vals_c[1:])))


if __name__ == "__main__":
    unittest.main()
