#!/usr/bin/env python3
"""Regression contract tests for v0.29.3 Photo Mode Depth of Field (DoF) systemic fix.

Guards all three root causes:
  1. guest_settings.cpp must enable DEPTH_OF_FIELD_ALLOWED across presets (only read
     by PhotoModeScreen @ 0xe71838, zero normal-racing impact).
  2. gfx_gles.cpp must enforce GL_NEAREST + GL_CLAMP_TO_EDGE on depth/depth-stencil
     textures (GLES 3.x §8.17 texture completeness), detect Reversed-Z dynamically via
     GL_DEPTH_RANGE, hide uRr3DofReversedZ from GL_ACTIVE_UNIFORMS, and remain free of
     std::mutex and temporary diagnostic readbacks.
  3. next_shaders.cpp must patch depth_of_field.fsh with branchless Reversed-Z CoC
     unprojection and halo-free 9-tap Gaussian bokeh while preserving stock varying
     signatures (v_TexCoord0/1/2 -> 0x0a/0xaaa) and stock PASS_4_COMPOSIT, with no
     early return, no smoothstep, and no GL_OES_standard_derivatives.
"""

from pathlib import Path
import unittest

REPO = Path(__file__).resolve().parents[2]
NATIVE = REPO / "native-switch"
GUEST_SETTINGS_CPP = NATIVE / "source" / "guest_settings.cpp"
NEXT_HPP = NATIVE / "include" / "rr3" / "next_shaders.hpp"
NEXT_CPP = NATIVE / "source" / "gfx" / "next_shaders.cpp"
GLES_CPP = NATIVE / "source" / "gfx" / "gfx_gles.cpp"


class PhotoModeDofContractTest(unittest.TestCase):
    def test_guest_settings_allows_photomode_dof(self):
        src = GUEST_SETTINGS_CPP.read_text(encoding="utf-8")
        self.assertIn('{"DEPTH_OF_FIELD_ALLOWED", "true"}', src)
        self.assertNotIn('{"DEPTH_OF_FIELD_ALLOWED", "false"}', src)

    def test_gles_depth_completeness_and_reversed_z_wiring(self):
        src = GLES_CPP.read_text(encoding="utf-8")
        for token in (
            "isDepthTexFormat(",
            "isTrackedDepthTex(",
            "trackDepthTex(",
            "GL_NEAREST",
            "GL_CLAMP_TO_EDGE",
            "0x88F0",  # GL_DEPTH24_STENCIL8
            "0x84F9",  # GL_DEPTH_STENCIL
            "0x1902",  # GL_DEPTH_COMPONENT
            "kDofReversedZUniformName",
            "dofReversedZLoc",
            "s_sceneDepthReversed",
            "GL_DEPTH_RANGE",
            "addHiddenUniformIndex(next_shaders::kDofReversedZUniformName)",
        ):
            self.assertIn(token, src, f"Missing GLES DoF contract token: {token}")

        # Temporary diagnostic probes must not ship in release builds
        for forbidden in ("dof-draw", "dof-depth-tex", "dof-depth-param", "dof-prog-link", "s_dofDiagLogs"):
            self.assertNotIn(forbidden, src, f"Temporary diagnostic probe left in gfx_gles.cpp: {forbidden}")

        # Hardware safety: zero std::mutex in non-comment lines
        code = "\n".join(line.split("//", 1)[0] for line in src.splitlines())
        self.assertNotIn("std::mutex", code)

    def test_dof_shader_maxwell_safe_and_reversed_z_aware(self):
        hpp = NEXT_HPP.read_text(encoding="utf-8")
        self.assertIn("PhotoDof = 8", hpp)
        self.assertIn('kDofReversedZUniformName = "uRr3DofReversedZ"', hpp)

        cpp = NEXT_CPP.read_text(encoding="utf-8")
        p1_start = cpp.index("kDofPass1Replacement")
        p2_start = cpp.index("kDofBlurReplacement")
        p2_end = cpp.index(")GLSL\";", p2_start)
        dof_block = cpp[p1_start:p2_end]

        for token in (
            "uniform mediump float uRr3DofReversedZ;",
            "mix(depth + u_Proj_33,",
            "-depth + 0.5 * (1.0 + u_Proj_33)",
            "varying lowp vec2 v_TexCoord1;",
            "varying lowp vec2 v_TexCoord2;",
            "vec2(v_TexCoord1) - vec2(v_TexCoord2)",
            "PASS_3_HORIZONTAL_BLUR",
            "blurred * b, b",
        ):
            self.assertIn(token, dof_block, f"Missing DoF GLSL contract token: {token}")

        # Guardrails against Eden/Maxwell shader recompiler crashes
        for forbidden in ("return;", "smoothstep(", "GL_OES_standard_derivatives"):
            self.assertNotIn(forbidden, dof_block, f"Forbidden construct in DoF shader: {forbidden}")

        # PASS_4_COMPOSIT must stay stock unmodified
        self.assertNotIn("kDofPass4Replacement", cpp)


if __name__ == "__main__":
    unittest.main()
