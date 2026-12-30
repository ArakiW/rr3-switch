#!/usr/bin/env python3
"""Regression contracts for v0.41.6:
1. AC Track Mod VFS overlay strictly scoped to explicit Custom Race / TT sessions
   (never hijacking RR3's native Brands Hatch Garage/Showroom or normal Career Pre-Race Intro).
2. Pre-seal ARM64 NULL CareerEvent* hardware MMU crash guards for Custom Cup & Time Trial
   plus safe InRace -> MainMenu -> Relaunch state machine and tierObj/carDesc null guards.
3. Auto-clear boot recovery marker after frame 15, purge stale status=armed-only crash markers,
   and gate developer sidecar logs behind percall=1.
"""

from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "source"
INC = ROOT / "include" / "rr3"


class CustomRaceStabilityAndCleanLogsTest(unittest.TestCase):
    def test_track_overlay_strictly_scoped_to_custom_races(self) -> None:
        mod_hpp = (INC / "mod_manager.hpp").read_text(encoding="utf-8")
        mod_cpp = (SRC / "mod_manager.cpp").read_text(encoding="utf-8")
        tt_cpp = (SRC / "timetrial_mode.cpp").read_text(encoding="utf-8")

        self.assertIn("void modManagerSetTrackOverlayArmed(bool armed);", mod_hpp)
        self.assertIn("bool modManagerTrackOverlayArmed();", mod_hpp)
        self.assertIn("void modManagerSetTrackOverlayLaunching(bool launching);", mod_hpp)
        self.assertIn("void modManagerSetGuestGlobal(uintptr_t guestGlobalAddr);", mod_hpp)

        # Default disarmed at boot so MainMenu/Garage & Career pre-race intros stay stock Brands Hatch.
        self.assertIn("std::atomic<bool> g_trackOverlayArmed{false};", mod_cpp)
        self.assertIn("g_trackOverlayArmed.load(std::memory_order_acquire)", mod_cpp)
        # Live real-time sceneState guard inside modManagerTryResolveOverlay
        self.assertIn("kModGuestSceneStateOff = 448ULL", mod_cpp)
        self.assertIn("if (sc == 3)", mod_cpp)

        # Armed ONLY during explicit custom race launch on matching AC track mod; disarmed on menu/normal race.
        self.assertIn("modManagerSetGuestGlobal(G);", tt_cpp)
        self.assertIn("modManagerSetTrackOverlayArmed(useTrackModOverlay);", tt_cpp)
        self.assertIn("modManagerSetTrackOverlayLaunching(useTrackModOverlay);", tt_cpp)
        self.assertIn("modManagerSetTrackOverlayArmed(false);", tt_cpp)

    def test_custom_cup_and_tt_null_career_event_preseal_guards(self) -> None:
        linker = (SRC / "multi_dso_linker.cpp").read_text(encoding="utf-8")
        tt_cpp = (SRC / "timetrial_mode.cpp").read_text(encoding="utf-8")

        self.assertIn("kCustomNullCaveVa = 0x009876C0ULL", linker)
        self.assertIn("0x2A1F03E4U, 0xB4000054U, 0xB9400284U, 0x141AD8ECU", linker)
        self.assertIn("0x2A1F03E4U, 0xB4000053U, 0xB9400264U, 0x141AD933U", linker)
        self.assertIn("0xB5000040U, 0xD65F03C0U, 0xA9BE7BFDU, 0x140B824CU", linker)
        self.assertIn("0x2A1F03E2U, 0xB4000048U, 0xB9400102U, 0x141AE939U", linker)
        self.assertIn('"custom-cup-null-event-guard-1"', linker)
        self.assertIn('"custom-cup-null-event-guard-2"', linker)
        self.assertIn('"custom-cup-null-gridpos-guard"', linker)
        self.assertIn('"custom-tt-null-event-guard"', linker)
        self.assertIn('"custom-cup-laps-warn-nop"', linker)

        # Safe InRace -> MainMenu -> Relaunch state machine and tierObj/carDesc null checks
        self.assertIn("bool g_relaunchAfterMenu{false};", tt_cpp)
        self.assertIn("if (curScene == 2)", tt_cpp)
        self.assertIn("if (curScene == 1)", tt_cpp)
        self.assertIn("if (tierObj != 0 && isReadableRange(tierObj, 0x20))", tt_cpp)
        self.assertIn("reason=unreadable_car_desc", tt_cpp)

    def test_clean_boot_recovery_and_dev_log_gating(self) -> None:
        gvp = (SRC / "guest_view_probe.cpp").read_text(encoding="utf-8")
        rec = (SRC / "recovery_guard.cpp").read_text(encoding="utf-8")
        tr = (SRC / "guest_teardown_repair.cpp").read_text(encoding="utf-8")
        main_cpp = (SRC / "main.cpp").read_text(encoding="utf-8")
        pb = (SRC / "pthread_bridge.cpp").read_text(encoding="utf-8")
        rsp = (SRC / "race_state_probe.cpp").read_text(encoding="utf-8")
        jni = (SRC / "jni_bridge.cpp").read_text(encoding="utf-8")

        # Auto-clear guarded-action.pending after 15 live frames
        self.assertIn("if (frames == 15)", gvp)
        self.assertIn('completeGuardedAction(\n                "sdmc:/switch/rr3-native-rehost.guarded-action.pending")', gvp)
        # Purge stale empty status=armed crash markers on boot & clean exit
        self.assertIn("purgeStaleArmedCrashFiles()", rec)
        self.assertIn("bool g_crashRecorded = false;", rec)
        # Gate teardown-repair.log & egl-probe.log behind gfxPerCallLog()
        self.assertIn("void repairLog(const char* line) {\n    if (!gfxPerCallLog()) {", tr)
        self.assertIn("if (gfxPerCallLog()) {\n        std::FILE* f = std::fopen(kEglWatchdogPath", gvp)
        self.assertIn("if (!rr3::gfxPerCallLog()) {\n            (void)std::remove(kGuestViewLogPath);", main_cpp)
        # Gate noisy non-error dev warnings behind gfxPerCallLog()
        self.assertIn('if (rr3::gfxPerCallLog()) {\n                guestViewWideLog("cond-wait-abandoned"', pb)
        self.assertIn('if (rr3::gfxPerCallLog()) {\n            appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",\n                                "gate-show-message"', jni)
        self.assertGreaterEqual(rsp.count("if (!gfxPerCallLog()) {\n        return;\n    }"), 5)


if __name__ == "__main__":
    unittest.main()
