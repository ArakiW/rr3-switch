#!/usr/bin/env python3
"""Contract test for custom livery decal baking (GlyphVector.renderToTexture).

Verifies that native-switch/source/jni_compat/classes/glyph_vector.cpp honours
every requirement of RR3's Android GlyphVector.java:349-370 and BAKE_DECAL_*
fragment shaders:

  1. Pixel upload format is GL_LUMINANCE (0x1909) / GL_UNSIGNED_BYTE (0x1401),
     matching GLUtils.texSubImage2D(..., 6409, 5121) and BAKE_DECAL_*'s
     `decalTexture.r` alpha read (GL_ALPHA fails with GL_INVALID_OPERATION on
     a GL_LUMINANCE texture and samples .r == 0.0).
  2. Ink-box vertical centring matches GlyphVector.java:361:
       rect.top  = -offsetY - boundsH
       baselineY = (h - boundsH * f) * 0.5f - rect.top * f
     so tall art glyphs (ascent up to 2.75 em) stay centred inside [0..h)
     rather than clipping off the top at negative Y.
  3. Coverage rows are flipped vertically (y <-> h - 1 - y) before upload to
     match GlyphVector.java:357-358 (canvas.translate(0, h); canvas.scale(1, -1)).
  4. High-res decal textures (1024/2048 px) accept scales >= 64.0 (up to 1024.0).
  5. Single-glyph rasterizer allows wide vinyls (> 512 px, up to 2048 px).
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
REPO = ROOT.parent
GLYPH_CPP = ROOT / "source" / "jni_compat" / "classes" / "glyph_vector.cpp"
JAVA_GV = REPO / "reverse" / "java" / "sources" / "com" / "firemint" / "realracing" / "GlyphVector.java"
GLSL_DUMP = REPO / ".build" / "rr3-glsl-dump"


def extract_gv_render_to_texture(src: str) -> str:
    start = src.index("jboolean gv_renderToTexture(")
    end = src.index("const ManagedMethod g_glyphVectorMethods[]", start)
    return src[start:end]


def check_source_contract() -> None:
    src = GLYPH_CPP.read_text(encoding="utf-8")
    fn = extract_gv_render_to_texture(src)

    # 1. Must upload GL_LUMINANCE (NOT GL_ALPHA!)
    assert "::glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_LUMINANCE," in fn, (
        "gv_renderToTexture must upload GL_LUMINANCE to match GlyphVector.java:367 "
        "(6409) and BAKE_DECAL_* decalTexture.r")
    assert "GL_ALPHA" not in fn, (
        "gv_renderToTexture must not pass GL_ALPHA to glTexSubImage2D")

    # 2. Exact baselineY sign contract (minus rectTop * f, NOT plus!)
    assert "const float rectTop = -facade->offsetY - facade->boundsH;" in fn, (
        "gv_renderToTexture missing rectTop derivation")
    assert "(static_cast<float>(h) - inkH) * 0.5f - rectTop * f;" in fn, (
        "gv_renderToTexture baselineY must match GlyphVector.java:361: "
        "((h - boundsH*f)*0.5f) - (rect.top * f)")

    # 3. Vertical row flip matching canvas.translate(0, h); canvas.scale(1, -1);
    assert "for (int y = 0; y < h / 2; ++y)" in fn and "h - 1 - y" in fn, (
        "gv_renderToTexture must vertically flip rows to match GlyphVector.java:357-358")

    # 4. Scale guard allows high-res decal scales >= 64.0
    assert "scale <= 1024.f" in fn and "scale < 64.f" not in fn, (
        "gv_renderToTexture must accept scales >= 64.0 for 1024/2048 decal textures")

    # 5. Art faces do not substitute CJK fallback in renderToTexture
    assert "fallback = isArtFace(face) ? nullptr : cjkFace();" in fn, (
        "gv_renderToTexture must disable CJK fallback for art/decal faces")

    # 6. Wide stripe glyphs (> 512 px) are not clipped in rasterizeSingleGlyph
    rstart = src.index("bool rasterizeSingleGlyph(")
    rfn = src[rstart:]
    assert "if (bmpW > 2048) bmpW = 2048;" in rfn and "if (bmpH > 2048) bmpH = 2048;" in rfn, (
        "rasterizeSingleGlyph must allow glyphs up to 2048 px (not clamp at 512 px)")


def check_geometry_math() -> None:
    """Verify exact numeric agreement with GlyphVector.java:356-363 across vinyl sizes."""
    cases = [
        # (w, h, offsetX, offsetY, boundsW, boundsH, scale)
        (1024, 1024, 0.0, -1.0, 140.0, 152.0, 6.0),     # tall decal at 1024px
        (2048, 2048, -4.0, -1.0, 28.0, 22.0, 72.0),     # small-pt decal scaled >64x for 2048px
        (512, 512, -2.0, -12.0, 120.0, 60.0, 3.5),      # descender + wide stripe
    ]
    for w, h, offset_x, offset_y, bounds_w, bounds_h, f in cases:
        # Java Rect fields from glyph_vector.cpp:1738-1744
        rect_left = -offset_x
        rect_bottom = -offset_y
        rect_top = rect_bottom - bounds_h

        # GlyphVector.java:359-361
        java_pen_x = (w - bounds_w * f) * 0.5 - rect_left * f
        java_baseline_y = (h - bounds_h * f) * 0.5 - rect_top * f

        # Production C++ formula in gv_renderToTexture
        ink_w = bounds_w * f
        ink_h = bounds_h * f
        cpp_pen_x = (w - ink_w) * 0.5 + offset_x * f
        cpp_rect_top = -offset_y - bounds_h
        cpp_baseline_y = (h - ink_h) * 0.5 - cpp_rect_top * f

        assert abs(java_pen_x - cpp_pen_x) < 1e-4, f"penX mismatch: {java_pen_x} vs {cpp_pen_x}"
        assert abs(java_baseline_y - cpp_baseline_y) < 1e-4, (
            f"baselineY mismatch: {java_baseline_y} vs {cpp_baseline_y}")

        # Rendered ink span in bitmap before flip must sit strictly centred in [0..h]
        ink_top_px = cpp_baseline_y + rect_top * f
        ink_bot_px = cpp_baseline_y + rect_bottom * f
        assert ink_top_px >= -1e-3 and ink_bot_px <= h + 1e-3, (
            f"decal ink clipped outside [0..{h}]: [{ink_top_px}, {ink_bot_px}]")
        assert abs((ink_top_px + ink_bot_px) * 0.5 - h * 0.5) < 1e-3, (
            f"decal ink not vertically centred in {h}: [{ink_top_px}, {ink_bot_px}]")


def check_oracle_agreement() -> None:
    if JAVA_GV.is_file():
        java = JAVA_GV.read_text(encoding="utf-8", errors="replace")
        assert "GLUtils.texSubImage2D(3553, 0, 0, 0, bitmapCreateBitmap, 6409, 5121);" in java
        assert "canvas.scale(1.0f, -1.0f);" in java
    if GLSL_DUMP.is_dir():
        bake_files = [
            p for p in GLSL_DUMP.glob("*.glsl")
            if "decalTexture.r" in p.read_text(encoding="utf-8", errors="replace")
        ]
        assert bake_files, "expected dumped BAKE_DECAL_* shaders reading decalTexture.r"


def main() -> int:
    check_source_contract()
    check_geometry_math()
    check_oracle_agreement()
    print("PASS: decal renderToTexture matches GL_LUMINANCE, centring, vertical flip, and >64x scale")
    return 0


if __name__ == "__main__":
    sys.exit(main())
