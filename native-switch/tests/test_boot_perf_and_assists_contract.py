#!/usr/bin/env python3
"""Contracts for boot/load optimizations, DriverAssists popup dismiss, and GL diagnostics."""

from pathlib import Path


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    gfs = (root / "source" / "guest_filesystem.cpp").read_text(encoding="utf-8")
    gfs_hpp = (root / "include" / "rr3" / "guest_filesystem.hpp").read_text(encoding="utf-8")
    ginput = (root / "source" / "guest_input.cpp").read_text(encoding="utf-8")
    gtouch = (root / "source" / "guest_touch_hw.cpp").read_text(encoding="utf-8")
    gprobe = (root / "source" / "guest_view_probe.cpp").read_text(encoding="utf-8")
    gtrace = (root / "source" / "guest_view_trace.cpp").read_text(encoding="utf-8")
    bmisc = (root / "source" / "bionic_misc_shims.cpp").read_text(encoding="utf-8")

    # 1. Boot & loading optimizations: RomFS cache, coherent SD stat cache,
    #    64 KiB write buffering, guarded vehicle alias, CPU FastLoad boost.
    assert "kRomfsStatCacheSlots = 16384" in gfs
    assert "kSdStatCacheSlots = 8192" in gfs
    assert "static Mutex s_romfsStatCacheMutex" in gfs
    assert "static Mutex s_sdStatCacheMutex" in gfs
    gfs_code_lines = [l for l in gfs.splitlines() if not l.lstrip().startswith("//")]
    assert not any("std::mutex" in l or "#include <mutex>" in l for l in gfs_code_lines), (
        "never use std::mutex on guest-visible paths"
    )
    assert "isMutableSdPositivePath" in gfs
    assert "sdStatCacheInvalidate(" in gfs
    assert "sdStatCacheClear()" in gfs
    assert "std::setvbuf(file, nullptr, _IOFBF, 65536)" in gfs
    assert 'std::strstr(guestPath, "vehicles/") != nullptr' in gfs

    assert "guestTrackLoadingActive" in gfs_hpp
    assert "clearGuestTrackLoading" in gfs_hpp
    gprobe_code = [l for l in gprobe.splitlines() if not l.lstrip().startswith("//")]
    assert not any("ApmCpuBoostMode_FastLoad" in l for l in gprobe_code), (
        "guest_view_probe.cpp must never invoke ApmCpuBoostMode_FastLoad "
        "(throttles GPU to 76.8 MHz and forces unstable boost OC)"
    )
    assert "track-load-enter" in gprobe
    assert "track-load-exit" in gprobe

    # 2. Pre-race DriverAssists popup dismiss: latch ONLY DriverAssists.gui
    #    (not the non-blocking AssistsPopupper.gui HUD tooltip).
    assert "guestDriverAssistsPopupActive" in gfs_hpp
    assert "clearGuestDriverAssistsPopup" in gfs_hpp
    assert 'std::strstr(counted, "gui/processed/DriverAssists.gui") != nullptr' in gfs
    assert 'std::strstr(counted, "gui/processed/AssistsPopupper.gui")' not in gfs
    assert '"hud-assists-ok"' in ginput
    assert "633, 578" in ginput
    assert "clearGuestDriverAssistsPopup()" in ginput
    assert "clearGuestDriverAssistsPopup()" in gtouch

    # 3. GL failure diagnostics + checkerboard-verified error texture latch +
    #    neutral dark-grey texImage2D-fixup (no synthetic magenta).
    assert "0xF0FFu" in gtrace and "0x000Fu" in gtrace
    assert '"error-tex-upload"' in gtrace
    assert '"error-tex-bind"' in gtrace
    assert '"gl-tex-upload-fail"' in gtrace
    assert '"gl-fbo-incomplete"' in gtrace
    assert '"shader-compile-fail"' in gtrace
    assert '"gl-link-fail"' in gtrace
    assert "fill[i * 4 + 0] = 32;" in gtrace
    assert "fill[i * 4 + 1] = 32;" in gtrace
    assert "fill[i * 4 + 2] = 32;" in gtrace
    # Temporary ad-hoc diagnostics must not ship in release builds.
    assert '"grid-draw-sample"' not in gtrace
    assert '"track-teximg"' not in gtrace
    assert '"ctex-veh-upload"' not in gtrace

    # 4. File-backed mmap capacity and mutex protection.
    assert "kMaximumMappings = 512" in bmisc
    assert "Mutex gMappingMutex" in bmisc

    # 5. Tutorial spotlight softlock guard (CALLOUT_F1_GROUP orphan auto-dismiss,
    #    BTN_B suppression during mandatory spotlight, and manual unstuck button).
    ui_probe = (root / "source" / "ui_control_probe.cpp").read_text(encoding="utf-8")
    assert "kRookieMgrGotVa" in ui_probe and "0x1F6D840ULL" in ui_probe
    assert "kHideSpotlightVa" in ui_probe and "0x1384A94ULL" in ui_probe
    assert "kGuiSetVisibleVa" in ui_probe and "0x10BD714ULL" in ui_probe
    assert "pumpTutorialSpotlightGuard(" in ginput
    assert "guestTutorialSpotlightBlocksBack()" in ginput
    assert '"auto-orphan-f1-callout"' in ui_probe
    assert '"tutorial-spotlight-dismissed"' in ui_probe

    # 6. Real-Switch FPS optimizations: CAS 3D-frame-only gate, teardown boot
    #    retirement, text-probe fast path, cached usleep bias, and regression
    #    guards (never enable MESA_NO_ERROR=1; never disable USE_PAUSE_BLUR under
    #    AAA-SimRigTV-MaxEffects HDR which causes 1D vertical-stripe track render).
    main_cpp = (root / "source" / "main.cpp").read_text(encoding="utf-8")
    gset_cpp = (root / "source" / "guest_settings.cpp").read_text(encoding="utf-8")
    assert 'setenv("MESA_NO_ERROR", "1"' not in main_cpp
    assert '{"USE_PAUSE_BLUR", "true"}' in gset_cpp
    assert '{"USE_PAUSE_BLUR", "false"}' not in gset_cpp
    assert "drew3dThisFrame" in gprobe
    assert "retireGuestTeardownRepairAfterBoot()" in gprobe
    assert "gfxTextProbeAnyEnabled()" in gtrace
    assert "static std::atomic<uintptr_t> s_cachedBias" in bmisc

    # 7. Guest-callback host thread stack safety: both alertPumpWorker and
    #    jniJavaSideWorker install GuestTlsScope and invoke guest code, so both
    #    must carry full 256 KiB stacks (0x4000 overflowed inside guestMkdir ->
    #    resolvePathImpl after a race), and applyVolumeFirstAssetOrder must stay
    #    noinline so resolvePathImpl does not allocate its 5.5 KiB scratch buffers
    #    on every path lookup.
    jni_cpp = (root / "source" / "jni_bridge.cpp").read_text(encoding="utf-8")
    assert "constexpr uint32_t kAlertPumpStackSize = 0x40000;" in jni_cpp
    assert "constexpr uint32_t kJavaSideThreadStackSize = 0x40000;" in jni_cpp
    assert "[[gnu::noinline]] void applyVolumeFirstAssetOrder(" in gfs

    print("PASS: boot performance, DriverAssists popup, tutorial guard, FPS, and stack contracts")


if __name__ == "__main__":
    main()
