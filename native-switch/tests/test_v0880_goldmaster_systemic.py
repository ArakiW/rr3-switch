#!/usr/bin/env python3
"""v0.88.0 Gold-Master Systemic Hardening Regression Tests.

Pins all systemic real-Switch root-cause fixes discovered from live hardware logs:
  1. Time Trial HUD / Manual Shift Pill O(1) glyph cache + dirty-state repaint
     skip + verified in-RAM Switch OS shared font priority (eliminates 48-73 ms
     every-83ms CPU freezes across all 305 AC tracks & custom races).
  2. Mini Menu & Visual Picker verified in-RAM Switch OS shared font priority
     (eliminates 200-367 ms cold tab spikes while preventing emulator tofu boxes).
  3. RR3 GlyphVector verified in-RAM Switch OS shared font priority ahead of
     disk-backed Noto OTF fallback for non-art CJK glyphs.
  4. RR3 streaming decompression buffer raised to official 20 MiB (0x1400000)
     via GOT-verified .bss override (0x1F70AB0 -> 0x1FB517C), eliminating 3 MB
     overflow errors across 1,850+ HD liveries, 4K vehicle masks & 2K sprites.
  5. Rally-only / hysteresis particle reload gating (eliminates 9x mid-race
     tarmac gravel-trap synchronous reloads on F1/GT circuits).
  6. Zero production glReadPixels GPU pipeline stalls in cas_sharpen.cpp and
     deferred SD settings flush on Focus-loss / Exit-request lifecycle hooks.
"""
from __future__ import annotations

import pathlib
import unittest

NS_ROOT = pathlib.Path(__file__).resolve().parents[1]


class TestV0880GoldMasterSystemic(unittest.TestCase):
    def test_timetrial_hud_glyph_cache_and_ram_shared_fonts(self) -> None:
        tt = (NS_ROOT / "source" / "timetrial_mode.cpp").read_text("utf-8")
        for tok in (
            "struct HudGlyphEntry",
            "kHudGlyphTableSize = 512",
            "verifyHudSharedFontFace(",
            "g_hudFtSharedOk",
            "lookupOrRasterizeHudGlyph(",
            "computeHudVisualDigest(",
            "g_hudLastDigest",
            '"hud-font-init"',
            '"hud-perf"',
        ):
            self.assertIn(tok, tt, f"timetrial_mode.cpp missing {tok}")
        # hudDrawText must use cached glyphs rather than uncached FT_Load_Glyph
        draw_start = tt.index("void hudDrawText(")
        draw_end = tt.index("uint64_t computeHudVisualDigest(", draw_start)
        draw_body = tt[draw_start:draw_end]
        self.assertIn("lookupOrRasterizeHudGlyph(", draw_body)
        self.assertNotIn("FT_Load_Glyph(", draw_body)
        self.assertNotIn("/ 255u", draw_body)

    def test_overlay_verified_ram_shared_fonts_and_particle_hysteresis(self) -> None:
        cur = (NS_ROOT / "source" / "guest_currency.cpp").read_text("utf-8")
        for tok in (
            "verifyOverlaySharedFontFace(",
            "g_ftSharedOk",
            '"overlay-font-init"',
            "onRallyTrack",
            "s_pendingEnvFrames",
            "requiredStable",
            "600ULL",
        ):
            self.assertIn(tok, cur, f"guest_currency.cpp missing {tok}")
        # pickOverlayFaceForCodepoint must guard non-OTF slots via g_ftSharedOk
        pick_start = cur.index("FT_Face pickOverlayFaceForCodepoint(")
        pick_end = cur.index("inline uint32_t rgbaPack(", pick_start)
        pick_body = cur[pick_start:pick_end]
        self.assertIn("if (slot != 0 && !g_ftSharedOk[slot]) continue;", pick_body)

    def test_glyph_vector_verified_ram_shared_fonts(self) -> None:
        gv = (NS_ROOT / "source" / "jni_compat" / "classes" / "glyph_vector.cpp").read_text("utf-8")
        for tok in (
            "verifySharedRamFace(",
            "verifiedSharedFontFace(",
            "slot.verifiedRam",
        ):
            self.assertIn(tok, gv, f"glyph_vector.cpp missing {tok}")

    def test_streaming_decompression_buffer_20mb_override(self) -> None:
        jni = (NS_ROOT / "source" / "jni_bridge.cpp").read_text("utf-8")
        for tok in (
            "applyGuestStreamingBufferFloor()",
            "kStreamingBufGotElfVa = 0x1F70AB0ULL",
            "kStreamingBufVarElfVa = 0x1FB517CULL",
            "kStreamingBufTargetBytes = 0x1400000",
            '"streaming-buffer-cap"',
            "svcQueryMemory(",
        ):
            self.assertIn(tok, jni, f"jni_bridge.cpp missing {tok}")
        onload_idx = jni.index("GuestJniOnLoadProbe runGuestJniOnLoad(")
        call_idx = jni.index("applyGuestStreamingBufferFloor();", onload_idx)
        collect_idx = jni.index('collectGuestExports("JNI_OnLoad"', onload_idx)
        self.assertLess(call_idx, collect_idx, "20 MiB buffer cap must apply before JNI_OnLoad")

    def test_zero_production_glreadpixels_and_exit_flush(self) -> None:
        cas = (NS_ROOT / "source" / "gfx" / "cas_sharpen.cpp").read_text("utf-8")
        code_lines = [l for l in cas.splitlines() if not l.lstrip().startswith("//")]
        self.assertFalse(
            any("glReadPixels(" in l for l in code_lines),
            "cas_sharpen.cpp must not call glReadPixels in production post-process",
        )
        plat = (NS_ROOT / "source" / "switch_platform.cpp").read_text("utf-8")
        hook_start = plat.index("void onAppletHookCallback(")
        hook_end = plat.index("Result runModalSwkbd(", hook_start)
        hook_body = plat[hook_start:hook_end]
        self.assertGreaterEqual(
            hook_body.count("switchPlatformFlushDeferredSave();"),
            2,
            "onAppletHookCallback must flush deferred SD settings on focus loss and exit request",
        )


if __name__ == "__main__":
    unittest.main()
