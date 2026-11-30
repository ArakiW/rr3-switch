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
    assert "ApmCpuBoostMode_FastLoad" in gprobe
    assert "track-load-boost-enter" in gprobe
    assert "track-load-boost-exit" in gprobe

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

    print("PASS: boot performance, DriverAssists popup, and GL diagnostic contracts")


if __name__ == "__main__":
    main()
