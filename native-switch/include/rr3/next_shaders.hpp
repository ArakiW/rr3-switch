#pragma once

#include "rr3/switch_platform.hpp"

#include <cstdint>
#include <string>

namespace rr3 {
namespace next_shaders {

// Uniform name injected into patched 3D scene fragment shaders and transparently
// hidden from RR3's GL_ACTIVE_UNIFORMS / glGetActiveUniform reflection queries.
constexpr const char* kUniformName = "uRr3NextParams";
constexpr const char* kSurfaceUniformName = "uRr3SurfaceParams";
constexpr const char* kDofReversedZUniformName = "uRr3DofReversedZ";

enum class ShaderFamily : uint8_t {
    None = 0,
    CarPaint = 1,      // RR3 vehicle bodywork / cab / glass (carf.xsh, 330 variants)
    TrackRoad = 2,     // RR3 normal-mapped asphalt/road (ground_normf.xsh, 9 variants)
    TrackMirror = 3,   // RR3 reflective trackside glass/hemisphere (reflect_hemispheref.xsh, 6 variants)
    TrackWorld = 4,    // RR3 lightmapped track scenery/guardrails/walls (basicf.xsh, 93 variants)
    CarInterior = 5,   // RR3 cockpit & rollcage interior (car_interior.fsh, 3 variants)
    TrackFence = 6,    // RR3 wirefences, catchfences & metal poles (basic_lighting.fsh, 20 variants)
    VertexHelper = 7,  // Paired 3D view/half-vector vertex shaders (basic.vsh 93 + basic_lighting.vsh 20)
    PhotoDof = 8,      // Photo Mode 4-pass Depth of Field (depth_of_field.fsh, 4 passes)
    CarMirror = 9,     // RR3 real-time cockpit/side rearview mirrors (mirror.fsh)
};

struct PatchResult {
    ShaderFamily family{ShaderFamily::None};
    bool patched{false};
    int injections{0};
};

// Classifies a GLSL vertex or fragment shader source without requiring it to
// match a patch anchor, so program family tracking stays accurate even when
// Next Shaders are disabled or a shader variant falls back to stock GLSL.
ShaderFamily classifyGuestShader(const std::string& original);

// Classifies a GLSL vertex or fragment shader source and, when it belongs to one
// of RR3's 3D scene families, emits a GLES 2.0-strict enhanced GLSL source driven
// live by `uniform mediump vec4 uRr3NextParams;`
// (x=clearcoat, y=wetness, z=fakeGi, w=metalPbr).
// Non-3D shaders (UI, fonts, particles, shadow maps, blur, livery bake) return
// patched=false untouched.
PatchResult patchGuestShader(const std::string& original,
                             std::string& outPatched);

// Compatibility alias for callers expecting fragment-or-general patching.
inline PatchResult patchGuestFragmentShader(const std::string& original,
                                            std::string& outPatched) {
    return patchGuestShader(original, outPatched);
}

// Lock-free live runtime shader parameters updated from SwitchSettings and
// lazily uploaded in __wrap_glUseProgram only when generation changes.
struct LiveParams {
    float clearcoat{0.60f};
    float wetness{0.42f};
    float fakeGi{0.55f};
    float metalPbr{0.68f};
    uint32_t generation{1u};
};

void syncLiveParamsFromSettings(const platform::SwitchSettings& settings);
LiveParams getLiveParams();

// Lock-free live road/track surface type updated from per-wheel FMC + track mod.json:
//   0=Tarmac, 1=Gravel, 2=Dirt, 3=Grass, 4=Concrete, 5=Snow
void setLiveSurfaceType(int surfaceType);
int getLiveSurfaceType();

const char* shaderFamilyName(ShaderFamily fam);

}  // namespace next_shaders
}  // namespace rr3
