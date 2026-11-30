#!/usr/bin/env python3
"""Contracts & host execution tests for the in-game Money Editor, fast boot, and menu smoothness."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    gfs = (root / "source" / "guest_filesystem.cpp").read_text(encoding="utf-8")
    gprobe = (root / "source" / "guest_view_probe.cpp").read_text(encoding="utf-8")
    gtrace = (root / "source" / "guest_view_trace.cpp").read_text(encoding="utf-8")
    cchttp = (root / "source" / "jni_compat" / "classes" / "cc_http_request.cpp").read_text(encoding="utf-8")
    rstate = (root / "source" / "race_state_probe.cpp").read_text(encoding="utf-8")
    curr_hpp = (root / "include" / "rr3" / "guest_currency.hpp").read_text(encoding="utf-8")
    curr_cpp = (root / "source" / "guest_currency.cpp").read_text(encoding="utf-8")

    # 1. Fast boot: merge locally-installed update entries into base list +
    #    warm-boot caching for repairInstalledCopies and buildConsistentAssetList.
    assert "gConsistentUpdatesEntries" in gfs
    assert "updateAssetAlreadyInstalledLocally" in gfs
    assert "kBootRepairStampPath" in gfs
    assert "kBootUpdatesStampPath" in gfs
    assert '"upd-merge-v1\\n"' in gfs
    assert "appended=%u" in gfs

    # 2. Zero std::mutex on guest-visible paths (cc_http_request & guest_currency).
    import re
    for name, src in (("cc_http_request.cpp", cchttp), ("guest_currency.cpp", curr_cpp)):
        stripped = re.sub(r"/\*.*?\*/", "", src, flags=re.DOTALL)
        stripped = re.sub(r"//[^\n]*", "", stripped)
        assert "std::mutex" not in stripped and "#include <mutex>" not in stripped, (
            f"{name} must not use std::mutex on guest-visible paths"
        )
    assert "static Mutex g_assetResponsesMutex" in cchttp
    assert "std::move(body)" in cchttp

    # 3. Menu smoothness: duplicate cc-cell-poll removed, heavy startup/menu probes gated,
    #    heartbeat avoids periodic fsync after frame 120, menu-idle race probe throttled,
    #    program-cache fast-path latched when unsupported.
    assert gprobe.count("appendGuestBootLine(\"sdmc:/switch/rr3-native-rehost.guest-view.log\",\n                                cc, 74, 0);") == 1
    assert "if (frames == 0 && gfxPerCallLog())" in gprobe
    assert "if (renderTarget != 0 && frames < 600 && gfxPerCallLog())" in gprobe
    assert "writeGuestBootProgressNoSync(progressPath, \"frame-loop-heartbeat\"" in gprobe
    assert "g_progCacheUnsupported" in gtrace
    assert "inMenuIdle" in rstate

    # 4. In-game Money Editor: verified RR3 native VAs, safe memory checks,
    #    L+R+Minus combo, GL state restoration, wired into guest_view_probe.cpp.
    for token in (
        "0x10AB9A8ULL",
        "0x9D0ACCULL",
        "0x9CE3F0ULL",
        "0x9CE6DCULL",
        "0x9CEA68ULL",
        "0x1F6D818ULL",
        "0x13A14B8ULL",
        "0x13A1E20ULL",
        "static_assert(sizeof(CurrencyAddResult) == 40",
        "HidNpadButton_L | HidNpadButton_R | HidNpadButton_Minus",
        "guestViewSetHostBinding(true)",
        "guestViewSetHostBinding(false)",
        "money-edit-applied",
    ):
        assert token in curr_cpp, f"missing {token} in guest_currency.cpp"

    assert "rr3/guest_currency.hpp" in gprobe
    assert "pumpGuestMoneyEditor(" in gprobe
    assert "renderGuestMoneyOverlay(" in gprobe
    assert "releaseGuestMoneyOverlayGl();" in gprobe

    # 5. Host C++ execution test of the production parser, clamping, delta math, and formatting.
    compiler = os.environ.get("RR3_HOST_CXX") or shutil.which("g++") or shutil.which("clang++")
    assert compiler, "host C++ compiler required to exercise guest_currency.hpp"
    test_cpp = r"""
#include <cassert>
#include <cstring>
#include "rr3/guest_currency.hpp"

int main() {
    using namespace rr3::currency;

    // Basic absolute + delta + comment + formatting config.
    MoneyConfig cfg{};
    parseMoneyConfigText(
        "# RR3 money config\n"
        "rs = 50,000,000\n"
        "gold = +12_500\n"
        "ms = -100000\n"
        "reset_ms_daily = 1\n"
        "overlay_frame = 240\n",
        cfg);
    assert(cfg.hasRs && !cfg.rsDelta && cfg.rsValue == 50000000LL);
    assert(cfg.hasGold && cfg.goldDelta && cfg.goldValue == 12500LL);
    assert(cfg.hasMs && cfg.msDelta && cfg.msValue == -100000LL);
    assert(cfg.resetMsDaily);
    assert(!cfg.applied);
    assert(cfg.overlayFrame == 240ULL);
    assert(cfg.hasAnyEdit());

    // Applied flag detection.
    MoneyConfig appliedCfg{};
    parseMoneyConfigText("rs=999\napplied=1\n", appliedCfg);
    assert(appliedCfg.applied);

    // Clamping & overflow protection.
    assert(computeTargetBalance(1000, 50000000, false, kMaxRs) == 50000000LL);
    assert(computeTargetBalance(1000, 999999999999LL, false, kMaxRs) == kMaxRs);
    assert(computeTargetBalance(1000, -5000, true, kMaxRs) == 0LL);
    assert(computeTargetBalance(kMaxGold - 5, 100, true, kMaxGold) == kMaxGold);
    assert(computeTargetBalance(500, 250, true, kMaxMs) == 750LL);

    // Comma formatting.
    char buf[32]{};
    formatWithCommas(0, buf, sizeof(buf));
    assert(std::strcmp(buf, "0") == 0);
    formatWithCommas(99999999LL, buf, sizeof(buf));
    assert(std::strcmp(buf, "99,999,999") == 0);
    formatWithCommas(5000000LL, buf, sizeof(buf));
    assert(std::strcmp(buf, "5,000,000") == 0);
    formatWithCommas(-1234567LL, buf, sizeof(buf));
    assert(std::strcmp(buf, "-1,234,567") == 0);
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="rr3-money-test-") as directory:
        src_path = Path(directory) / "test.cpp"
        exe_path = Path(directory) / ("test.exe" if os.name == "nt" else "test")
        src_path.write_text(test_cpp, encoding="utf-8")
        subprocess.run(
            [compiler, "-std=c++20", "-I", str(root / "include"), str(src_path), "-o", str(exe_path)],
            check=True,
        )
        subprocess.run([str(exe_path)], check=True)

    print("PASS: money editor, fast-boot asset merge, and menu smoothness contracts & host C++ tests")


if __name__ == "__main__":
    main()
