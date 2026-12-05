#!/usr/bin/env python3
"""Verify stutter fixes (UI tree scan & USB HID rescan) and percall log gating."""

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "source"


def read(rel: str) -> str:
    return (SRC / rel).read_text(encoding="utf-8")


def main() -> int:
    ui = read("ui_control_probe.cpp")
    assert "uiControlHasPendingRequests()" in ui
    assert "g_sample.screensLive > 0 && !gfxUiAutoPressEnabled()" in ui

    raw_hid = read("raw_hid.cpp")
    assert "#if defined(__SWITCH__)\n" in raw_hid
    assert "if (poll == 1u)" in raw_hid

    teardown = read("guest_teardown_repair.cpp")
    assert "(seen % 1024u) == 0u" not in teardown
    assert "__atomic_load_n(&g_guestTeardownRepairSettled, __ATOMIC_RELAXED) == 0u" in teardown

    input_cpp = read("guest_input.cpp")
    assert input_cpp.count("if (!rr3::gfxPerCallLog())") >= 2
    assert "if (rr3::gfxPerCallLog()) {\n        logGamepadState(" in input_cpp

    touch_cpp = read("guest_touch.cpp")
    assert '#include "rr3/gfx_backend.hpp"' in touch_cpp
    assert 'std::strcmp(phase, "touch-hw-inject") != 0' in touch_cpp

    touch_hw = read("guest_touch_hw.cpp")
    assert '"touch-hw-finger"' in touch_hw and "gfxPerCallLog()" in touch_hw

    doors = read("jni_compat/classes/rr3_InputDoors.cpp")
    assert 'if (gfxPerCallLog()) {\n        appendGuestBootLine(kGuestViewLogPath, "input-door"' in doors

    rstate = read("race_state_probe.cpp")
    assert rstate.count("if (!gfxPerCallLog()) {\n        return;\n    }") >= 2

    rmetrics = read("race_metrics_probe.cpp")
    assert "if (!gfxPerCallLog()) {\n        return;\n    }" in rmetrics

    gfs = read("guest_filesystem.cpp")
    assetlist_fn = gfs.split("[[gnu::noinline]] void logAssetListRequest(const char* guestPath")[1].split("\n}\n")[0]
    guard_token = "if (!rr3::gfxPerCallLog()) {\n        return;\n    }"
    assert guard_token in assetlist_fn
    assert assetlist_fn.index(guard_token) < assetlist_fn.index('appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",\n                        "assetlist-req"')
    assert "void logGuiCensusSummary(const char* why) {\n    if (!rr3::gfxPerCallLog())" in gfs
    assert '"opendir-ok"' in gfs and "directory == nullptr || rr3::gfxPerCallLog()" in gfs

    gfx = read("gfx/gfx_backend.cpp")
    assert "log = (frame == 1 || frame == 120);" in gfx

    gv = read("jni_compat/classes/glyph_vector.cpp")
    assert 'if (rr3::gfxPerCallLog()) {\n                char details[160];' in gv

    jb = read("jni_bridge.cpp")
    assert 'if (rr3::gfxPerCallLog()) {\n            char detail[256];' in jb

    vp = read("guest_view_probe.cpp")
    assert "s_census == 1u || s_census == 180u ||\n                       (s_census % 600u) == 0u" in vp
    assert "if (gfxPerCallLog() && s_census % audioPeriod == 1u" in vp

    print("PASS: UI scan bypass, Switch HID rescan elimination, and compact logging gates verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
