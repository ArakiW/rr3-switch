#!/usr/bin/env python3
"""Host C++ unit & source contract tests for v0.29.0 Real Racing Next Visual Engine & Pseudo-RT Shaders."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
NATIVE = REPO / "native-switch"
GLSL_DUMP_DIR = REPO / ".build" / "rr3-glsl-dump"
NEXT_HPP = NATIVE / "include" / "rr3" / "next_shaders.hpp"
NEXT_CPP = NATIVE / "source" / "gfx" / "next_shaders.cpp"
CAS_HPP = NATIVE / "include" / "rr3" / "cas_sharpen.hpp"
CAS_CPP = NATIVE / "source" / "gfx" / "cas_sharpen.cpp"
GLES_CPP = NATIVE / "source" / "gfx" / "gfx_gles.cpp"
CURRENCY_CPP = NATIVE / "source" / "guest_currency.cpp"
CONF_EXAMPLE = NATIVE / "card" / "rr3-switch.conf.example"

HOST_TEST_CPP = r"""
#include "rr3/next_shaders.hpp"
#include "rr3/switch_platform.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using namespace rr3::next_shaders;
using namespace rr3::platform;

namespace {

int countOccurrences(const std::string& s, const char* sub) {
    int n = 0;
    size_t pos = 0;
    const size_t slen = std::strlen(sub);
    while ((pos = s.find(sub, pos)) != std::string::npos) {
        ++n;
        pos += slen;
    }
    return n;
}

bool bracesBalanced(const std::string& s) {
    int depth = 0;
    for (char c : s) {
        if (c == '{') ++depth;
        else if (c == '}') {
            --depth;
            if (depth < 0) return false;
        }
    }
    return depth == 0;
}

void testSettingsAndLiveParams() {
    SwitchSettings def{};
    assert(def.nextStyle == NextLookStyle::Next);
    assert(def.acesToneMap == AcesToneMapLevel::Standard);
    assert(def.bloomLevel == BloomLevel::Cinema);
    assert(def.clearcoatLevel == ClearcoatLevel::Enhanced);
    assert(def.trackSurface == TrackSurfaceMode::Damp);
    assert(def.fakeGiLevel == FakeGiLevel::Natural);
    assert(def.metalPbrLevel == MetalPbrLevel::Realism);
    assert(def.ssaoLevel == SsaoLevel::Standard);
    assert(def.ssrMode == SsrMode::WetOnly);
    assert(def.fxaaEnabled == true);

    // Format / parse round-trip across all 3 built-in presets
    SwitchSettings presets[3]{};
    applyNextVisualsPreset(presets[0]);
    applyNextWetShowcasePreset(presets[1]);
    applyStockVisualsPreset(presets[2]);

    for (const SwitchSettings& orig : presets) {
        char buf[2048]{};
        const size_t n = formatSwitchConfig(orig, buf, sizeof(buf));
        assert(n > 0 && n < sizeof(buf));
        SwitchSettings rt{};
        applyStockVisualsPreset(rt);
        if (orig.nextStyle == NextLookStyle::Off) {
            applyNextWetShowcasePreset(rt);
        }
        const char* p = buf;
        while (*p != '\0') {
            const char* nl = std::strchr(p, '\n');
            std::string line = nl ? std::string(p, nl - p) : std::string(p);
            parseSwitchConfigLine(line.c_str(), rt);
            if (!nl) break;
            p = nl + 1;
        }
        assert(rt.nextStyle == orig.nextStyle);
        assert(rt.acesToneMap == orig.acesToneMap);
        assert(rt.bloomLevel == orig.bloomLevel);
        assert(rt.clearcoatLevel == orig.clearcoatLevel);
        assert(rt.trackSurface == orig.trackSurface);
        assert(rt.fakeGiLevel == orig.fakeGiLevel);
        assert(rt.metalPbrLevel == orig.metalPbrLevel);
        assert(rt.ssaoLevel == orig.ssaoLevel);
        assert(rt.ssrMode == orig.ssrMode);
        assert(rt.fxaaEnabled == orig.fxaaEnabled);
        assert(rt.casSharpen == orig.casSharpen);
        assert(rt.smokeLevel == orig.smokeLevel);
    }

    // Lock-free atomic live parameter sync & generation bump
    SwitchSettings s{};
    applyStockVisualsPreset(s);
    syncLiveParamsFromSettings(s);
    LiveParams p0 = getLiveParams();
    assert(std::fabs(p0.clearcoat - 0.0f) < 0.002f);
    assert(std::fabs(p0.wetness - 0.0f) < 0.002f);
    assert(std::fabs(p0.fakeGi - 0.0f) < 0.002f);
    assert(std::fabs(p0.metalPbr - 0.0f) < 0.002f);

    // Identical write must not unnecessarily bump generation
    syncLiveParamsFromSettings(s);
    assert(getLiveParams().generation == p0.generation);

    applyNextWetShowcasePreset(s);
    syncLiveParamsFromSettings(s);
    LiveParams p1 = getLiveParams();
    assert(p1.generation != p0.generation);
    assert(std::fabs(p1.clearcoat - 1.0f) < 0.002f);
    assert(std::fabs(p1.wetness - 1.0f) < 0.002f);
    assert(std::fabs(p1.fakeGi - 1.0f) < 0.002f);
    assert(std::fabs(p1.metalPbr - 1.0f) < 0.002f);

    // Lock-free atomic surface type clamp (0=Tarmac..5=Snow)
    setLiveSurfaceType(-3);
    assert(getLiveSurfaceType() == 0);
    setLiveSurfaceType(2);
    assert(getLiveSurfaceType() == 2);
    setLiveSurfaceType(99);
    assert(getLiveSurfaceType() == 5);
    setLiveSurfaceType(0);
    assert(getLiveSurfaceType() == 0);
}

void testSyntheticShaders() {
    const std::string carSrc =
        "varying mediump vec2 v_EdotN;\n"
        "void main()\n{\n"
        "  fragColour.rgb *= diffuse;\n"
        "  fragColour.rgb += reflectionpaint*diffuseLightingReduction*paintReduction*fresnelEffect*contrastEffect*groundReflectionScale;\n"
        "  fragColour.a += u_GlassFresnelFeedbackScale*cubeHighRes.r*float(gl_FrontFacing);\n"
        "  gl_FragColor = fragColour;\n}\n";
    std::string patched;
    PatchResult pr = patchGuestFragmentShader(carSrc, patched);
    assert(pr.patched && pr.family == ShaderFamily::CarPaint && pr.injections == 3);
    assert(countOccurrences(patched, "uniform mediump vec4 uRr3NextParams;") == 1);
    assert(bracesBalanced(patched));
    // Idempotent: second patch must be no-op
    std::string patched2;
    assert(!patchGuestFragmentShader(patched, patched2).patched);

    const std::string roadSrc =
        "uniform mediump vec3 u_EyePosModelSpace;\n"
        "varying mediump vec2 v_DetailMapCoord;\n"
        "void main()\n{\n"
        "  mediump vec3 lm = getColourFromLightmap(lightMap);\n"
        "#ifdef SPEC\n"
        "  fragColour.rgb += specular;\n"
        "#endif\n"
        "  gl_FragColor = fragColour;\n}\n";
    pr = patchGuestFragmentShader(roadSrc, patched);
    assert(pr.patched && pr.family == ShaderFamily::TrackRoad);
    assert(patched.find("rr3RoadFres") != std::string::npos);
    assert(bracesBalanced(patched));

    const std::string uiSrc =
        "uniform lowp sampler2D s_Texture0;\n"
        "varying mediump vec2 v_TexCoord0;\n"
        "void main()\n{\n"
        "  gl_FragColor = texture2D(s_Texture0, v_TexCoord0);\n}\n";
    assert(!patchGuestFragmentShader(uiSrc, patched).patched);
    assert(classifyGuestShader(uiSrc) == ShaderFamily::None);
    assert(classifyGuestShader("//  car_interior.fsh\nvoid main(){gl_FragColor=vec4(1.0);}") == ShaderFamily::CarInterior);
    assert(classifyGuestShader("//  car.fsh\nvoid main(){gl_FragColor=vec4(1.0);}") == ShaderFamily::CarPaint);
    assert(classifyGuestShader("//  basic.fsh\nvoid main(){gl_FragColor=vec4(1.0);}") == ShaderFamily::TrackWorld);
    assert(classifyGuestShader("//  basic_low.fsh\nvoid main(){gl_FragColor=vec4(1.0);}") == ShaderFamily::TrackWorld);
    assert(classifyGuestShader("//  basic_lighting.fsh\nvoid main(){gl_FragColor=vec4(1.0);}") == ShaderFamily::TrackFence);
    assert(classifyGuestShader("//  mirror.fsh\nvoid main(){gl_FragColor=vec4(1.0);}") == ShaderFamily::CarMirror);
}

void testRealDumpedShaders(const char* dir) {
    int total = 0;
    int counts[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".glsl") continue;
        ++total;
        std::ifstream ifs(entry.path(), std::ios::binary);
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string src = ss.str();
        std::string patched;
        const PatchResult pr = patchGuestShader(src, patched);
        if (pr.patched) {
            ++counts[static_cast<int>(pr.family)];
            if (pr.family == ShaderFamily::VertexHelper) {
                assert(patched.find("vRr3ViewDir") != std::string::npos ||
                       patched.find("v_Rr3FlatPos") != std::string::npos ||
                       patched.find("vRr3ViewModel") != std::string::npos);
                assert(patched.find("gl_Position") != std::string::npos);
            } else if (pr.family == ShaderFamily::PhotoDof) {
                assert(patched.find("uniform mediump float uRr3DofReversedZ;") != std::string::npos);
                assert(patched.find("stepUV * 4.0") != std::string::npos);
                assert(patched.find("return;") == std::string::npos);
                assert(patched.find("GL_OES_standard_derivatives") == std::string::npos);
                assert(patched.find("gl_FragColor") != std::string::npos);
            } else if (pr.family == ShaderFamily::CarMirror) {
                assert(patched.find("rr3MirTint") != std::string::npos);
                assert(patched.find("rr3MirOvercast") != std::string::npos);
                assert(countOccurrences(patched, "uniform mediump vec4 uRr3NextParams;") == 1);
                assert(patched.find("gl_FragColor") != std::string::npos);
            } else {
                assert(countOccurrences(patched, "uniform mediump vec4 uRr3NextParams;") == 1);
                assert(patched.find("gl_FragColor") != std::string::npos);
                const bool isFlatAero = patched.find("//  flat_colour.fsh") != std::string::npos;
                const bool isCarShadow = patched.find("//  shadow.fsh") != std::string::npos;
                if ((pr.family == ShaderFamily::CarPaint && !isFlatAero && !isCarShadow) ||
                    pr.family == ShaderFamily::CarInterior) {
                    // Hero vehicle keeps crisp negative LOD bias
                    assert(patched.find("-0.45") != std::string::npos);
                } else if (pr.family == ShaderFamily::TrackRoad) {
                    // Track asphalt keeps crisp negative LOD bias so road texture never softens
                    assert(patched.find("-0.42") != std::string::npos);
                } else if (pr.family == ShaderFamily::TrackWorld) {
                    // Track curbs/walls/sponsors/buildings get crisp -0.46 mip bias (CLOUDS stay 0.0)
                    assert(patched.find("-0.45") == std::string::npos);
                    assert(patched.find("-0.42") == std::string::npos);
                    assert(patched.find("-0.58") == std::string::npos);
                    if (patched.find("#define CLOUDS") == std::string::npos) {
                        assert(patched.find("-0.46") != std::string::npos);
                    }
                } else if (pr.family == ShaderFamily::CarMirror) {
                assert(patched.find("rr3MirTint") != std::string::npos);
                assert(patched.find("rr3MirOvercast") != std::string::npos);
                assert(countOccurrences(patched, "uniform mediump vec4 uRr3NextParams;") == 1);
                assert(patched.find("gl_FragColor") != std::string::npos);
            } else {
                    // Track fence/mirror/flat_colour/shadow must NOT apply negative LOD bias
                    assert(patched.find("-0.45") == std::string::npos);
                    assert(patched.find("-0.42") == std::string::npos);
                    assert(patched.find("-0.26") == std::string::npos);
                    assert(patched.find("-0.58") == std::string::npos);
                }
                if (pr.family == ShaderFamily::CarPaint && !isFlatAero && !isCarShadow) {
                    // GT7 candy-deep clearcoat, HDR 512 cubemap, zero-fog crystal glass,
                    // headlight/LED inner optics, cabin leather, machined rims & PCF soft shadows
                    assert(patched.find("rr3Candy") != std::string::npos);
                    assert(patched.find("rr3HdrCube") != std::string::npos);
                    assert(patched.find("rr3SkyBand") != std::string::npos);
                    assert(patched.find("rr3GroundBand") != std::string::npos);
                    assert(patched.find("rr3IsDarkAero") != std::string::npos);
                    assert(patched.find("rr3NeutralHoriz") != std::string::npos);
                    assert(patched.find("rr3GroundDark") != std::string::npos);
                    assert(patched.find("rr3Flake") != std::string::npos);
                    assert(patched.find("rr3DecalMask") != std::string::npos);
                    assert(patched.find("rr3SeamGap") != std::string::npos);
                    assert(patched.find("rr3Ridge") != std::string::npos);
                    assert(patched.find("rr3Slope") != std::string::npos);
                    assert(patched.find("rr3FlakeTint") != std::string::npos);
                    assert(patched.find("rr3CarbonWeave") != std::string::npos);
                    assert(patched.find("rr3PcfR") != std::string::npos);
                    assert(patched.find("rr3OptEmit") != std::string::npos);
                    assert(patched.find("rr3CabLeather") != std::string::npos);
                    assert(patched.find("rr3GFres") != std::string::npos);
                    assert(patched.find("rr3GPeak") != std::string::npos);
                    assert(patched.find("rr3GOptRefl") != std::string::npos);
                    assert(patched.find("rr3PixOneMinusNV") != std::string::npos);
                    assert(patched.find("rr3PixReflY") != std::string::npos);
                    assert(patched.find("rr3PRW") != std::string::npos);
                    assert(patched.find("rr3PBN") == std::string::npos);
                    assert(patched.find("rr3MCavity") != std::string::npos);
                    assert(patched.find("rr3TSheen") != std::string::npos);
                    if (patched.find("#define ROTOR_GLOW") != std::string::npos) {
                        assert(patched.find("rr3RotDisk") != std::string::npos);
                    }
                    // Anti-regression: never lift black bumpers/grilles or fog glass/headlights with flat sky veil
                    assert(patched.find("max(fragColour.rgb, rr3AeroBase)") == std::string::npos);
                    assert(patched.find("max(fragColour.rgb, rr3SaCharcoal)") == std::string::npos);
                    assert(patched.find("rr3GNeutralSky") == std::string::npos);
                    // Anti-regression: LIGHTS/LED_LIGHTS glow meshes never receive clearcoat/aero/specular glint
                    assert(patched.find("rr3OptGlint") == std::string::npos);
                    assert(patched.find("#if !defined(LIGHTS) && !defined(LED_LIGHTS)") != std::string::npos);
                    assert(patched.find("#if !defined(TIRE_INNER_RADIUS_SCALE) && !defined(ARMS) && !defined(LIGHTS) && !defined(LED_LIGHTS)") != std::string::npos);
                    // Phase 2 invariants: interior windshield backface flip/tint, lifted A-pillar floor, night chrome/spec scaling
                    assert(patched.find("if (!gl_FrontFacing) { rr3PN = -rr3PN; }") != std::string::npos);
                    assert(patched.find("rr3GBack") != std::string::npos);
                    assert(patched.find("rr3GIntFres") != std::string::npos);
                    assert(patched.find("mix(0.78, 1.03,") != std::string::npos);
                    assert(patched.find("mix(0.62, 1.02,") == std::string::npos);
                    assert(patched.find("rr3ChrDayScale") != std::string::npos);
                    assert(patched.find("rr3CcSpecCol") != std::string::npos);
                }
                if (pr.family == ShaderFamily::CarInterior) {
                    assert(patched.find("rr3ILeather") != std::string::npos);
                    assert(patched.find("rr3ICarbon") != std::string::npos);
                    assert(patched.find("rr3IGauge") != std::string::npos);
                    assert(patched.find("rr3IntPcfR") != std::string::npos);
                    assert(patched.find("rr3PcfR") != std::string::npos);
                    // Round-2 interior PBR contract: ultra-wide blurred cubemap ONLY (ZERO rr3SharpCube!),
                    // daytime indirect cabin bounce (no #000000 A-pillars), v_TexCoord1 classes 2.5..8.5,
                    // shadow UV clamp >1.75, post-shadow self-emissive screens, zero night milky wash
                    assert(patched.find("rr3SharpCube") == std::string::npos);
                    assert(patched.find("rr3CIrr") != std::string::npos);
                    assert(patched.find("rr3IDayBounce") != std::string::npos);
                    assert(patched.find("rr3CT1") != std::string::npos);
                    assert(patched.find("v_TexCoord1.x > 1.75") != std::string::npos);
                    assert(patched.find("rr3IShUv") != std::string::npos);
                    assert(patched.find("rr3MatU < 3.0") != std::string::npos);
                    assert(patched.find("rr3MatU < 8.0") != std::string::npos);
                    assert(patched.find("rr3IEmissiveMask") != std::string::npos);
                    assert(patched.find("if (rr3IEmissiveMask > 0.5)") >
                           patched.find("fragColour.rgb *= rr3IShadow;"));
                    assert(patched.find("vec3(0.10, 0.105, 0.115)") == std::string::npos);
                    assert(patched.find("vec3(0.13, 0.13, 0.135)") == std::string::npos);
                    assert(patched.find("smoothstep(0.76, 0.92, rr3ILuma)") == std::string::npos);
                }
                if (isCarShadow) {
                    assert(patched.find("rr3ShR1") != std::string::npos);
                    assert(patched.find("rr3ShR2") != std::string::npos);
                    assert(patched.find("rr3PcfR") != std::string::npos);
                }
                if (isFlatAero) {
                    // Pure GLES 2.0 dark painted aero wing / chassis shading (zero extensions, skips 2D UI)
                    assert(patched.find("GL_OES_standard_derivatives") == std::string::npos);
                    assert(patched.find("rr3FIsDark") != std::string::npos);
                    assert(patched.find("rr3FIs3d") != std::string::npos);
                }
                if (pr.family == ShaderFamily::TrackRoad) {
                    assert(patched.find("mix(0.50, 0.52") != std::string::npos);
                    assert(patched.find("rr3RoadContrast") != std::string::npos);
                    assert(patched.find("rr3MicroGlint") != std::string::npos);
                    assert(patched.find("rr3NeutralRoadSky") != std::string::npos);
                    assert(patched.find("rr3WetSq") != std::string::npos);
                    assert(patched.find("rr3PdlWave") != std::string::npos);
                    assert(patched.find("v_DetailMapCoord * 0.78539816") != std::string::npos);
                    assert(patched.find("mix(0.46, 0.30, rr3Puddle)") != std::string::npos);
                    assert(patched.find("rr3PdlWaveNS") != std::string::npos);
                    assert(patched.find("uRr3SurfaceParams") != std::string::npos);
                    assert(patched.find("rr3CrackLine") != std::string::npos);
                    assert(patched.find("rr3Scratch") != std::string::npos);
                    assert(patched.find("rr3OvercastPool") != std::string::npos);
                    assert(patched.find("rr3WetPk > 0.78") != std::string::npos);
                    assert(patched.find("rr3NPeak > 0.78") != std::string::npos);
                }
                if (pr.family == ShaderFamily::TrackWorld) {
                    assert(patched.find("mix(1.0, 0.95") != std::string::npos);
                    assert(patched.find("rr3WSculpt") != std::string::npos);
                    assert(patched.find("uRr3SurfaceParams") != std::string::npos);
                    assert(patched.find("vRr3WorldXZ") != std::string::npos);
                    assert(patched.find("rr3Horiz") != std::string::npos);
                    assert(patched.find("rr3TerrSlope") != std::string::npos);
                    assert(patched.find("rr3TerrMask") != std::string::npos);
                    assert(patched.find("rr3TerrNoise") != std::string::npos);
                    assert(patched.find("rr3TMacro") != std::string::npos);
                    assert(patched.find("rr3TFine") != std::string::npos);
                    assert(patched.find("rr3TNear") != std::string::npos);
                    assert(patched.find("rr3TUltra") != std::string::npos);
                    assert(patched.find("rr3TSpike") != std::string::npos);
                    assert(patched.find("rr3TPos = vRr3WorldXZ;") != std::string::npos);
                    assert(patched.find("rr3BelowEye") != std::string::npos);
                    assert(patched.find("rr3IsArch") != std::string::npos);
                    assert(patched.find("rr3ArchWin") != std::string::npos);
                    assert(patched.find("rr3APoolSky") != std::string::npos);
                    // Anti-regression: glow/beam/additive/alpha-modulated world quads never get wet sky or hard cutout
                    assert(patched.find("fragColour.a < 0.16") == std::string::npos);
                    assert(patched.find("uRr3NextParams.x >= -0.5 && fragColour.a < 0.35") != std::string::npos);
                    assert(patched.find("rr3WPeak > 0.78") != std::string::npos);
                    assert(patched.find("#if defined(SHADOW_MAP) && !defined(CLOUDS) && !defined(ADD_FOG) && !defined(VERTEX_COLOUR) && !defined(CURRENT_COLOUR) && !defined(ALPHA_MODULATE)") != std::string::npos);
                    assert(patched.find("#if defined(SHADOW_MAP) && !defined(CLOUDS) && !defined(PER_PIXEL_SPEC) && !defined(TRAMTRACKS) && !defined(ADD_FOG) && !defined(ALPHA_MODULATE) && !defined(VERTEX_COLOUR) && !defined(CURRENT_COLOUR)") != std::string::npos);
                }
                if (pr.family == ShaderFamily::TrackFence) {
                    assert(patched.find("#if !defined(ADD_FOG) && !defined(ALPHA_MODULATE)") != std::string::npos);
                }
            }
            assert(bracesBalanced(patched));
            // Verify idempotence
            std::string again;
            assert(!patchGuestShader(patched, again).patched);
        }
    }
    assert(total >= 1000);
    assert(counts[static_cast<int>(ShaderFamily::CarPaint)] == 336);
    assert(counts[static_cast<int>(ShaderFamily::CarInterior)] == 3);
    assert(counts[static_cast<int>(ShaderFamily::TrackRoad)] == 9);
    assert(counts[static_cast<int>(ShaderFamily::TrackMirror)] == 6);
    assert(counts[static_cast<int>(ShaderFamily::TrackWorld)] == 93);
    assert(counts[static_cast<int>(ShaderFamily::TrackFence)] == 20);
    assert(counts[static_cast<int>(ShaderFamily::VertexHelper)] == 449);
    assert(counts[static_cast<int>(ShaderFamily::PhotoDof)] == 4);
    assert(counts[static_cast<int>(ShaderFamily::CarMirror)] >= 1);
    std::printf("OK: verified %d real RR3 shaders (car=%d int=%d road=%d mirror=%d world=%d fence=%d vtx=%d dof=%d carmir=%d)\n",
                total, counts[1], counts[5], counts[2], counts[3], counts[4], counts[6], counts[7], counts[8], counts[9]);
}

}  // namespace

int main(int argc, char** argv) {
    testSettingsAndLiveParams();
    testSyntheticShaders();
    if (argc >= 2 && argv[1][0] != '\0') {
        testRealDumpedShaders(argv[1]);
    } else {
        std::printf("OK: verified synthetic shaders + Next settings + atomic params\n");
    }
    return 0;
}
"""


class NextVisualsContractTest(unittest.TestCase):
    def test_host_cpp_next_shaders_and_settings(self):
        build_dir = REPO / ".build"
        build_dir.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=build_dir, prefix="next-vis-test-") as work:
            work_path = Path(work)
            driver = work_path / "test_next.cpp"
            driver.write_text(HOST_TEST_CPP, encoding="utf-8")
            exe = work_path / ("next_test.exe" if os.name == "nt" else "next_test")
            cxx = os.getenv("RR3_HOST_CXX") or "g++"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{NATIVE / 'include'}",
                    str(driver),
                    str(NEXT_CPP),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            args = [str(exe)]
            if GLSL_DUMP_DIR.is_dir() and any(GLSL_DUMP_DIR.glob("*.glsl")):
                args.append(str(GLSL_DUMP_DIR))
            res = subprocess.run(args, check=True, capture_output=True, text=True, timeout=30)
            self.assertIn("OK:", res.stdout)

    def test_source_wiring_and_hardware_safety_invariants(self):
        # Zero std::mutex in non-comment code across all Next Visuals modules
        for path in (NEXT_HPP, NEXT_CPP, CAS_HPP, CAS_CPP, GLES_CPP, CURRENCY_CPP):
            code = "\n".join(
                line.split("//", 1)[0]
                for line in path.read_text(encoding="utf-8").splitlines()
            )
            self.assertNotIn("std::mutex", code, f"std::mutex forbidden in {path.name}")

        next_src = NEXT_CPP.read_text(encoding="utf-8")
        self.assertIn("#ifdef TIRE_INNER_RADIUS_SCALE", next_src)
        self.assertIn("!defined(TIRE_INNER_RADIUS_SCALE)", next_src)
        self.assertNotIn("#ifdef TIRES", next_src)
        self.assertNotIn("!defined(TIRES)", next_src)
        self.assertNotIn("GL_OES_standard_derivatives", next_src)

        gles_src = GLES_CPP.read_text(encoding="utf-8")
        for token in (
            '#include "rr3/next_shaders.hpp"',
            "patchGuestShader(",
            "next-shader-fallback",
            "next-shaders-linked",
            "hiddenUniformIdx",
            "hiddenUniformCount",
            "kSurfaceUniformName",
            "getLiveSurfaceType()",
            "GL_ACTIVE_UNIFORMS",
            "__wrap_glUseProgram",
            "__wrap_glDeleteShader",
            "__wrap_glDeleteProgram",
            "next_shaders::getLiveParams()",
            "live.metalPbr",
            "constexpr GLfloat cap = 16.0f;",
            "kDofReversedZUniformName",
            "isDepthTexFormat(",
            "GL_NEAREST",
            "s_sceneDepthReversed",
            "GL_DEPTH_CLEAR_VALUE",
            "GL_DEPTH_FUNC",
            "syncNextParamsForCurrentDraw",
            "isAdditiveBlendDst",
            "paramsZeroed",
            "__wrap_glEnable",
            "__wrap_glDisable",
            "__wrap_glBlendFunc",
            "__wrap_glBlendFuncSeparate",
            "__wrap_glDepthMask",
            "s_depthMaskEnabled",
            "softWorldDecal",
            "alphaTestWorld",
            "classifyGuestShader(",
            "weatherEffectiveMode()",
        ):
            self.assertIn(token, gles_src, f"Missing GLES Next hook: {token}")

        fs_src = (NATIVE / "source" / "guest_filesystem.cpp").read_text(encoding="utf-8")
        for token in (
            "hd-vehicles-patch.romfs",
            "hd-tracks.romfs",
            "tryWriteHdTrackTexturePath(",
            "hdTracksPackMounted(",
            "hd-models.romfs",
            "tryWriteHdModelPath(",
            "hdModelsPackMounted(",
        ):
            self.assertIn(token, fs_src, f"Missing HD pack VFS hook: {token}")

        settings_src = (NATIVE / "source" / "guest_settings.cpp").read_text(encoding="utf-8")
        exp_idx = settings_src.find("kExperimentalUltraOverrides")
        self.assertGreater(exp_idx, 0)
        self.assertIn('{"CUBE_MAP_DIMENSIONS", "1024"}', settings_src[exp_idx:exp_idx + 1200])

        cas_src = CAS_CPP.read_text(encoding="utf-8")
        for token in (
            "NextPostParams",
            "g_fxaaFbo",
            "kFxaaFragSrc",
            "g_bloomFboA",
            "g_bloomFboB",
            "g_ssaoFboA",
            "g_ssaoFboB",
            "g_ssrFbo",
            "kSsaoFragSrc",
            "kSsaoBlurFragSrc",
            "kSsrFragSrc",
            "acesNorm",
            "noiseGate",
            "GL_TEXTURE1",
            "GL_TEXTURE2",
            "GL_TEXTURE3",
            "GL_TEXTURE4",
            "glCopyTexSubImage2D(",
            "vec3 shTint = vec3(0.96, 0.99, 1.04);",
            "step(dC, 0.85)",
            "relCurv",
            "roadSlope",
            "yH_raw",
            "isHorizPlane",
            "archSumW",
            "carSumW",
            "sideShift",
            "dRoad0",
            "sYHraw",
            "sHorizOk",
            "sHasDepth",
            "sWetSheen",
            "sYMir",
            "sCarBaseY",
            "sSideShift",
            "ssrNotGrass",
            "ssrRoadGate",
            "ssrKeep",
            "extMaskRain",
            "spdSpray",
            "clLit",
            "clHi",
            "uDriveFx",
            "fbm3(",
            "vistaCol",
            "wWiperMode",
            "bladeRidge",
            "gravTrail",
            "shearX",
            "stGrid",
            "smoothstep(0.024, 0.042, float(wdNearC))",
            "wdNearC",
            "wetPatch",
            "nightSkyDamp",
            "cabinWarm",
            "cabinCool",
            "cycleFade",
            "86400.0",
            "resetWeatherAudioClock();",
        ):
            self.assertIn(token, cas_src, f"Missing post-process stage: {token}")

        # Verify exposure-neutral acesNorm curve math (zero +28% midtone inflation!)
        self.assertIn("vec3 num = lin * (lin + 0.30);", cas_src)
        self.assertIn("vec3 den = lin * (0.24 * lin + 0.70) + 0.36;", cas_src)
        self.assertNotIn("std::fmod(wTimeSec, 600.0)", cas_src)
        import math
        def aces_norm(x: float) -> float:
            lin = x * x
            num = lin * (lin + 0.30)
            den = lin * (0.24 * lin + 0.70) + 0.36
            return math.sqrt(max(0.0, min(1.0, num / den)))
        self.assertAlmostEqual(aces_norm(0.0), 0.0, places=5)
        self.assertAlmostEqual(aces_norm(0.5), 0.5, places=4)
        self.assertAlmostEqual(aces_norm(1.0), 1.0, places=5)
        prev = -1.0
        for i in range(101):
            v = aces_norm(i / 100.0)
            self.assertGreaterEqual(v, prev)
            prev = v

        cur_src = CURRENCY_CPP.read_text(encoding="utf-8")
        for token in (
            "kNextRowCount = 17",
            "4:Next画质",
            "4:NEXT GFX",
            "FXAA 3.11",
            "metalPbrLabel(",
            "ssaoLabel(",
            "ssrLabel(",
            "applyNextVisualsPreset(",
            "applyNextWetShowcasePreset(",
            "applyStockVisualsPreset(",
        ):
            self.assertIn(token, cur_src, f"Missing Tab 3 Next studio UI: {token}")

        conf_src = CONF_EXAMPLE.read_text(encoding="utf-8")
        for key in (
            "next_style=next",
            "aces_tonemap=standard",
            "hdr_bloom=cinema",
            "clearcoat_rt=enhanced",
            "track_surface=damp",
            "fake_gi=natural",
            "metal_pbr=realism",
            "ssao_contact=standard",
            "ssr_reflect=wet",
            "fxaa_aa=on",
        ):
            self.assertIn(key, conf_src, f"Missing config example key: {key}")


if __name__ == "__main__":
    unittest.main()
