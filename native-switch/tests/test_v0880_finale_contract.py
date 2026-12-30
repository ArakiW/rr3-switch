#!/usr/bin/env python3
"""v0.88.0 Grand Finale Contract Tests:
  - Lockstep Version 0.88.0 across version.hpp, Makefile, rr3.nmeta + New Year greeting
  - Live Per-Wheel & Aggregate FMC Surface Detection (CarPhysicsBody +0xCB0..+0xD70, +0xEB4)
  - Dynamic Surface x Weather x Rally/AWD Grip Physics + 4-Mode Drift Suite (Stock/Sport/Pro/RallyLoose)
  - Full Chase (NFS19) + Cockpit / First-Person Camera Customization Suite & Wiper Control
  - Live Telemetry Bridge to @gfx-shader (NextPostParams, next_shaders::setLiveSurfaceType, ParticleEnvMode)
  - Host C++ round-trip & compactness verification for rr3-switch.conf
"""
from __future__ import annotations

import pathlib
import shutil
import subprocess
import tempfile
import unittest

REPO = pathlib.Path(__file__).resolve().parents[2]
NS_ROOT = REPO / "native-switch"


def find_host_cxx() -> str | None:
    for cand in ("g++", "clang++"):
        path = shutil.which(cand)
        if path:
            return path
    return None


class TestV0880FinaleContract(unittest.TestCase):
    def test_version_lockstep_0_88_0_and_new_year_greeting(self) -> None:
        ver = (NS_ROOT / "include" / "rr3" / "version.hpp").read_text("utf-8")
        mk = (NS_ROOT / "Makefile").read_text("utf-8")
        nmeta = (NS_ROOT / "rr3.nmeta").read_text("utf-8")
        cur = (NS_ROOT / "source" / "guest_currency.cpp").read_text("utf-8")
        nui = (NS_ROOT / "source" / "native_ui.cpp").read_text("utf-8")
        self.assertIn('#define RR3_PORT_VERSION "0.88.0"', ver)
        self.assertIn("APP_VERSION := 0.88.0", mk)
        self.assertIn("<DisplayVersion>0.88.0</DisplayVersion>", nmeta)
        self.assertIn("滴滴叭叭祝大家新年快乐", cur)
        self.assertGreaterEqual(cur.count("drawFooterVersionBadge()"), 6)
        self.assertIn("滴滴叭叭祝大家新年快乐", nui)

    def test_live_fmc_surface_and_rally_physics_offsets(self) -> None:
        tt = (NS_ROOT / "source" / "timetrial_mode.cpp").read_text("utf-8")
        for tok in (
            "kPhysWheelSurfBaseOff = 0xCB0ULL",
            "kPhysWheelSurfStride = 0x40ULL",
            "kPhysAggSurfaceMaskOff = 0xEB4ULL",
            "kFmcBitKerb = 0x0800u",
            "kFmcBitGravel = 0x1000u",
            "kFmcBitDirt = 0x2000u",
            "kFmcBitRoad = 0x4000u",
            "kFmcBitGrass = 0x8000u",
            "DriftPhysicsMode::RallyLoose",
            "timeTrialLiveSurfaceType()",
            "timeTrialLiveLooseFraction()",
            "timeTrialLiveOnKerb()",
            "timeTrialLiveSteerAxis()",
            "applyCockpitFirstPersonCamera(",
            "m[12] -= m[8] * foreU;",
            "m[12] += m[4] * upU;",
            "maxUpCm = 4.0f - 3.0f * backFrac;",
            "g_cockpitLowRoofAtomic",
        ):
            self.assertIn(tok, tt, f"timetrial_mode.cpp missing v0.88.0 symbol: {tok}")
        self.assertNotIn("std::mutex", tt)
        self.assertNotIn("#include <mutex>", tt)

    def test_mod_manager_parses_rally_and_surface_metadata(self) -> None:
        mm_h = (NS_ROOT / "include" / "rr3" / "mod_manager.hpp").read_text("utf-8")
        mm_c = (NS_ROOT / "source" / "mod_manager.cpp").read_text("utf-8")
        for tok in ("char surface[16]", "bool isRally", "int gravelPct", "char rallyClass[24]"):
            self.assertIn(tok, mm_h)
        for tok in ('"surface"', '"is_rally"', '"gravel_pct"', '"rally_class"'):
            self.assertIn(tok, mm_c)

    def test_tab2_camera_wiper_drift_ui_and_rumble_bridge(self) -> None:
        cur = (NS_ROOT / "source" / "guest_currency.cpp").read_text("utf-8")
        for tok in (
            "kControlsRowCount = 25",
            "kControlsKeyRowFirst = 17",
            "kControlsKeyRowLast = 23",
            "kControlsPresetRow = 24",
            "wiperModeLabel(",
            "DriftPhysicsMode::RallyLoose",
            "resetAllCamTuning(",
            "COCKPIT SEAT FORE/AFT",
            "COCKPIT SEAT HEIGHT",
            "COCKPIT / 1P VIEW FOV",
            "COCKPIT LOOK-TO-APEX",
            "WINDSHIELD WIPERS",
        ):
            self.assertIn(tok, cur, f"guest_currency.cpp missing v0.88.0 UI token: {tok}")
        inp = (NS_ROOT / "source" / "guest_input.cpp").read_text("utf-8")
        self.assertIn("timeTrialLiveLooseFraction()", inp)
        self.assertIn("timeTrialLiveOnKerb()", inp)

    def test_telemetry_and_particle_bridge_wired(self) -> None:
        gvp = (NS_ROOT / "source" / "guest_view_probe.cpp").read_text("utf-8")
        for tok in (
            "post.steerNorm = rr3::timeTrialLiveSteerAxis();",
            "post.slipNorm =",
            "post.surfaceType = rr3::timeTrialLiveSurfaceType();",
            "post.wiperMode = static_cast<int>(ps.wiperMode);",
        ):
            self.assertIn(tok, gvp, f"guest_view_probe.cpp missing telemetry bridge: {tok}")
        tt = (NS_ROOT / "source" / "timetrial_mode.cpp").read_text("utf-8")
        self.assertIn("next_shaders::setLiveSurfaceType(", tt)
        vfs = (NS_ROOT / "source" / "guest_filesystem.cpp").read_text("utf-8")
        for tok in (
            "particles::ParticleEnvMode::DryTarmac",
            "particles::ParticleEnvMode::WetRain",
            "particles::ParticleEnvMode::RallyGravel",
            "particles::ParticleEnvMode::RallyDirt",
            "particles::buildEnhancedParticlesBin(raw.data(), raw.size(),",
        ):
            self.assertIn(tok, vfs, f"guest_filesystem.cpp missing particle env wiring: {tok}")

    def test_host_cpp_v0880_config_roundtrip_and_compactness(self) -> None:
        cxx = find_host_cxx()
        if cxx is None:
            self.skipTest("No host C++ compiler found")

        cpp_src = r"""
#include <cassert>
#include <cstdio>
#include <cstring>
#include "rr3/switch_platform.hpp"

using namespace rr3::platform;

int main() {
    // 1. Default config stays compact (new v0.88.0 keys omitted when default)
    SwitchSettings def{};
    assert(def.driftPhysicsMode == DriftPhysicsMode::Stock);
    assert(def.cockpitSeatForeCm == 0);
    assert(def.cockpitSeatHeightCm == 0);
    assert(def.cockpitFovOffset == 0);
    assert(def.cockpitLookApexPct == 0);
    assert(def.wiperMode == WiperMode::Auto);

    char defBuf[768];
    const size_t defN = formatSwitchConfig(def, defBuf, sizeof(defBuf));
    assert(defN > 100 && defN < sizeof(defBuf) - 64);
    assert(std::strstr(defBuf, "cockpit_seat_fore=") == nullptr);
    assert(std::strstr(defBuf, "wiper_mode=") == nullptr);

    // 2. Non-default v0.88.0 camera, wiper, and RallyLoose drift roundtrip
    SwitchSettings cfg{};
    cfg.driftPhysicsMode = DriftPhysicsMode::RallyLoose;
    cfg.cockpitSeatForeCm = 12;
    cfg.cockpitSeatHeightCm = -6;
    cfg.cockpitFovOffset = 14;
    cfg.cockpitLookApexPct = 105;
    cfg.wiperMode = WiperMode::Fast;

    char fullBuf[2048];
    const size_t n = formatSwitchConfig(cfg, fullBuf, sizeof(fullBuf));
    assert(n > 100 && n < sizeof(fullBuf));
    assert(std::strstr(fullBuf, "drift_physics=rally\n") != nullptr);
    assert(std::strstr(fullBuf, "cockpit_seat_fore=12\n") != nullptr);
    assert(std::strstr(fullBuf, "cockpit_seat_height=-6\n") != nullptr);
    assert(std::strstr(fullBuf, "cockpit_fov=14\n") != nullptr);
    assert(std::strstr(fullBuf, "cockpit_look_apex=105\n") != nullptr);
    assert(std::strstr(fullBuf, "wiper_mode=fast\n") != nullptr);

    SwitchSettings parsed{};
    char* cur = fullBuf;
    while (*cur != '\0') {
        char* nl = std::strchr(cur, '\n');
        if (nl != nullptr) *nl = '\0';
        parseSwitchConfigLine(cur, parsed);
        if (nl == nullptr) break;
        cur = nl + 1;
    }
    assert(parsed.driftPhysicsMode == DriftPhysicsMode::RallyLoose);
    assert(parsed.cockpitSeatForeCm == 12);
    assert(parsed.cockpitSeatHeightCm == -6);
    assert(parsed.cockpitFovOffset == 14);
    assert(parsed.cockpitLookApexPct == 105);
    assert(parsed.wiperMode == WiperMode::Fast);

    // 3. Clamping & aliases & resetAllCamTuning
    parseSwitchConfigLine("cockpit_seat_fore=99", parsed);
    parseSwitchConfigLine("cockpit_seat_height=-99", parsed);
    parseSwitchConfigLine("cockpit_fov_offset=99", parsed);
    parseSwitchConfigLine("cockpit_look_apex=999", parsed);
    parseSwitchConfigLine("wiper_mode=off", parsed);
    parseSwitchConfigLine("drift_physics=sport_slide", parsed);
    assert(parsed.cockpitSeatForeCm == 14);
    assert(parsed.cockpitSeatHeightCm == -10);
    assert(parsed.cockpitFovOffset == 20);
    assert(parsed.cockpitLookApexPct == 150);
    assert(parsed.wiperMode == WiperMode::Off);
    assert(parsed.driftPhysicsMode == DriftPhysicsMode::StreetDrift);

    // Roof/cantrail-safe clamp: -20cm fore clamps to -8cm, +10cm height clamps to +4cm
    parseSwitchConfigLine("cockpit_seat_fore=-20", parsed);
    parseSwitchConfigLine("cockpit_seat_height=10", parsed);
    assert(parsed.cockpitSeatForeCm == -8);
    assert(parsed.cockpitSeatHeightCm == 4);

    parsed.nfsCamDistPct = 80;
    parsed.nfsCamFovOffset = 10;
    resetAllCamTuning(parsed);
    assert(parsed.nfsCamDistPct == 100);
    assert(parsed.nfsCamFovOffset == 0);
    assert(parsed.cockpitSeatForeCm == 0);
    assert(parsed.cockpitSeatHeightCm == 0);
    assert(parsed.cockpitFovOffset == 0);
    assert(parsed.cockpitLookApexPct == 0);
    assert(parsed.wiperMode == WiperMode::Auto);

    std::printf("V0880_CPP_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src_p = pathlib.Path(td) / "v0880_test.cpp"
            exe_p = pathlib.Path(td) / "v0880_test.exe"
            src_p.write_text(cpp_src, encoding="utf-8")
            r = subprocess.run(
                [cxx, "-std=c++20", "-O2", f"-I{NS_ROOT / 'include'}", str(src_p), "-o", str(exe_p)],
                capture_output=True, text=True,
            )
            self.assertEqual(r.returncode, 0, f"Host C++ compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe_p)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"Host C++ test failed:\n{run.stderr}\n{run.stdout}")
            self.assertIn("V0880_CPP_OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
