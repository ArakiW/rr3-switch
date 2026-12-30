#!/usr/bin/env python3
"""Static architecture & safety contract tests for Switch Mod Manager & Standalone Time Trial Mode."""

from __future__ import annotations

import pathlib
import re
import unittest

NS_ROOT = pathlib.Path(__file__).resolve().parents[1]


class TestTimeTrialAndModContract(unittest.TestCase):
    def test_no_std_mutex_in_new_modules(self) -> None:
        for rel in (
            "include/rr3/mod_manager.hpp",
            "source/mod_manager.cpp",
            "include/rr3/timetrial_mode.hpp",
            "source/timetrial_mode.cpp",
        ):
            src = (NS_ROOT / rel).read_text(encoding="utf-8")
            self.assertNotIn("std::mutex", src, f"{rel} must never use std::mutex on libnx")
            self.assertNotIn("<mutex>", src, f"{rel} must not include <mutex>")

    def test_mod_overlay_hook_is_noinline_and_prioritized_in_vfs(self) -> None:
        vfs = (NS_ROOT / "source/guest_filesystem.cpp").read_text(encoding="utf-8")
        self.assertRegex(vfs, r"\[\[gnu::noinline\]\]\s+bool\s+tryWriteModOverlayPath\(")
        idx_mod = vfs.find("tryWriteModOverlayPath(output, outputSize, relative)")
        idx_hd = vfs.find("tryWriteHdVehicleTexturePath(output, outputSize, relative)")
        self.assertGreater(idx_mod, 0)
        self.assertGreater(idx_hd, idx_mod, "Mod overlay must run before HD packs in writeContentPath")
        self.assertIn("void guestFilesystemClearSdStatCache()", vfs)

    def test_timetrial_launcher_uses_verified_vas_and_guest_tls(self) -> None:
        tt = (NS_ROOT / "source/timetrial_mode.cpp").read_text(encoding="utf-8")
        for sym in (
            "0x1F6D648ULL",  # TrackManager GOT
            "0x1422D00ULL",  # TrackManager::SetCurrentTrack
            "0x13B6000ULL",  # CGlobal::SwitchScene
            "0x134F2F0ULL",  # RacerManager::Clear
            "0x135B7D4ULL",  # RacerManager::SetupGrid
            "0x1547E68ULL",  # CarMarket::GetCurrentCar
            "GuestTlsScope",
            "guestViewSetHostBinding(true)",
            "guestViewSetHostBinding(false)",
            "#version 100",
            "save/timetrial_records.json",
        ):
            self.assertIn(sym, tt, f"timetrial_mode.cpp missing required symbol/guard: {sym}")

    def test_overlay_menu_has_six_tabs_and_hud_hook(self) -> None:
        cur = (NS_ROOT / "source/guest_currency.cpp").read_text(encoding="utf-8")
        self.assertIn("kTimeTrialRowCount", cur)
        self.assertIn("(g_ui.activeTab + 1) % kTabCount", cur)
        self.assertIn("(g_ui.activeTab + kTabCount - 1) % kTabCount", cur)
        self.assertIn("customRaceRequestLaunch", cur)
        self.assertIn("modManagerSetActiveCarIndex", cur)
        self.assertIn("modManagerSetActiveTrackIndex", cur)
        linker = (NS_ROOT / "source/multi_dso_linker.cpp").read_text(encoding="utf-8")
        self.assertIn("applyMainGameCustomGridVtableHooks", linker)

        view = (NS_ROOT / "source/guest_view_probe.cpp").read_text(encoding="utf-8")
        self.assertIn("rr3::renderTimeTrialHud(", view)

        inp = (NS_ROOT / "source/guest_input.cpp").read_text(encoding="utf-8")
        self.assertIn("pumpTimeTrialMode(g_frameCounter);", inp)

    def test_switch_platform_persists_mod_and_timetrial_settings(self) -> None:
        plat = (NS_ROOT / "include/rr3/switch_platform.hpp").read_text(encoding="utf-8")
        for key in (
            "active_car_mod",
            "active_track_mod",
            "timetrial_hud",
            "timetrial_continuous",
            "timetrial_auto_mod_car",
            "timetrial_track_id",
            "custom_race_mode",
            "custom_race_laps",
            "custom_race_opponents",
            "custom_race_grid_pos",
        ):
            self.assertIn(key, plat, f"switch_platform.hpp missing config key {key}")

    def test_ac_car_physics_bridge_uses_verified_carperformance_offsets(self) -> None:
        mm_h = (NS_ROOT / "include/rr3/mod_manager.hpp").read_text(encoding="utf-8")
        mm_c = (NS_ROOT / "source/mod_manager.cpp").read_text(encoding="utf-8")
        tt = (NS_ROOT / "source/timetrial_mode.cpp").read_text(encoding="utf-8")
        for tok in ("powerScale", "brakeScale", "topSpeedKmh", "hasPhysics"):
            self.assertIn(tok, mm_h)
        for tok in ('"power_scale"', '"brake_scale"', '"top_speed_kmh"', "extractJsonFloat"):
            self.assertIn(tok, mm_c)
        for tok in (
            "kCarPerfModPtrOff = 0x298ULL",
            "kCarPerfPtrOff = 0x2D8ULL",
            "kCarPerfTopSpeedOff = 0x4C4ULL",
            "kCarPerfAccelOff = 0x4C8ULL",
            "kCarPerfBrakeOff = 0x4CCULL",
            "kCarPerfGripOff = 0x4D0ULL",
            "syncActiveAcCarPhysics(frame);",
            "ac-physics-applied",
        ):
            self.assertIn(tok, tt)

    def test_ac_gearbox_and_ev_single_two_speed_contract(self) -> None:
        mm_h = (NS_ROOT / "include/rr3/mod_manager.hpp").read_text(encoding="utf-8")
        mm_c = (NS_ROOT / "source/mod_manager.cpp").read_text(encoding="utf-8")
        tt = (NS_ROOT / "source/timetrial_mode.cpp").read_text(encoding="utf-8")
        dash = (NS_ROOT / "source/live_dash_hud.cpp").read_text(encoding="utf-8")
        for tok in ("int gears", "bool isEv", "float gearFracs[9]", "int gearFracCount"):
            self.assertIn(tok, mm_h)
        for tok in ('"gears"', '"is_ev"', '"gear_fracs"', "containsWordNoCase", "kTwoSpdEv", "kOneSpdEv"):
            self.assertIn(tok, mm_c)
        for tok in (
            "kCarGearboxPtrOff = 0x450ULL",
            "kGbCarDescPtrOff = 0x20ULL",
            "kGbNumGearsOff = 0x28ULL",
            "kGbFracsPtrOff = 0x38ULL",
            "kGbDownshiftRpmOff = 0x9CULL",
            "kGbMaxSpeedOff = 0xB0ULL",
            "gbDesc != carDesc",
            "ac-gearbox-applied",
        ):
            self.assertIn(tok, tt)
        for tok in ("gearCh = 'D'", "BAT 94", "liveGear", "liveNumGears", "gear_fracs"):
            self.assertIn(tok, dash)


if __name__ == "__main__":
    unittest.main()
