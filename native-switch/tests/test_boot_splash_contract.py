#!/usr/bin/env python3
"""Verify early pre-guest ArakiW boot splash presentation and EGL handoff."""

from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
MAIN = (ROOT / "source" / "main.cpp").read_text(encoding="utf-8")
SPLASH = (ROOT / "source" / "boot_splash.cpp").read_text(encoding="utf-8")
VIEW_PROBE = (ROOT / "source" / "guest_view_probe.cpp").read_text(encoding="utf-8")


def main() -> int:
    entry = MAIN.split("int main(", 1)[1]
    romfs = entry.index("const Result romfsResult = mountPortRomfs();")
    early_splash = entry.index("rr3::presentEarlyBootSplash()")
    ext_mount = entry.index("rr3::mountExternalData()", early_splash)
    assert romfs < early_splash < ext_mount, (
        "presentEarlyBootSplash() must run immediately after romfs mount and "
        "before external data / ELF linking / JNI creation"
    )
    assert entry.count("rr3::releaseEarlyBootSplashEgl()") >= 2

    assert "__real_eglSwapBuffers(" in SPLASH
    assert "gfxSkipFramebufferUi()" in SPLASH
    assert not re.search(r"(?<![A-Za-z0-9_])eglSwapBuffers\s*\(", SPLASH), (
        "boot_splash must use __real_eglSwapBuffers so guest frame count stays 0"
    )
    assert "adoptEarlyBootSplashEgl(" in SPLASH
    assert "rr3::adoptEarlyBootSplashEgl(" in VIEW_PROBE

    print("PASS: early ArakiW boot splash presents before guest load and hands EGL cleanly to view probe")
    return 0


if __name__ == "__main__":
    sys.exit(main())
