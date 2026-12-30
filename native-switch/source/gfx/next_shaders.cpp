#include "rr3/next_shaders.hpp"

#include <atomic>
#include <cstring>

namespace rr3 {
namespace next_shaders {

namespace {

// Lock-free live uniform state (zero std::mutex — Switch hardware safety rule).
// Packed as four 12-bit fixed-point channels (0..1000 => 0.000..1.000) plus a
// 16-bit generation counter inside a single 64-bit atomic word so readers always
// observe a completely coherent 4-channel tuple without locks.
//   bits  0..11: clearcoat (0..1000)
//   bits 12..23: wetness   (0..1000)
//   bits 24..35: fakeGi    (0..1000)
//   bits 36..47: metalPbr  (0..1000)
//   bits 48..63: generation (1..65535)
constexpr uint64_t packLive(uint64_t cc, uint64_t wet, uint64_t gi,
                            uint64_t metal, uint64_t gen) {
    return (cc & 0xFFFu) | ((wet & 0xFFFu) << 12) | ((gi & 0xFFFu) << 24) |
           ((metal & 0xFFFu) << 36) | ((gen & 0xFFFFu) << 48);
}

std::atomic<uint64_t> g_packedLive{packLive(600u, 420u, 550u, 680u, 1u)};
std::atomic<int> g_liveSurfaceType{0};

uint64_t floatToMilli(float v) {
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 1000u;
    return static_cast<uint64_t>(v * 1000.0f + 0.5f);
}

constexpr const char* kUniformDecl =
    "\nuniform mediump vec4 uRr3NextParams;\n";

constexpr const char* kRoadUniformDecl =
    "\nuniform mediump vec4 uRr3NextParams;\n"
    "uniform mediump vec4 uRr3SurfaceParams;\n";

constexpr const char* kCarVshVaryingDecl =
    "\n#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "varying highp vec3 vRr3ViewModel;\n"
    "#endif\n";

constexpr const char* kCarFshUniformAndVaryingDecl =
    "\nuniform mediump vec4 uRr3NextParams;\n"
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "uniform highp mat4 u_ModelToWorld;\n"
    "uniform highp vec4 u_SkyRotation;\n"
    "varying highp vec3 vRr3ViewModel;\n"
    "#endif\n";

constexpr const char* kWorldVaryingDecl =
    "\nvarying mediump vec3 vRr3ViewDir;\n"
    "varying mediump vec3 vRr3HalfVec;\n";

constexpr const char* kBasicWorldVaryingDecl =
    "\nvarying mediump vec4 vRr3ViewDir;\n"
    "varying mediump vec3 vRr3HalfVec;\n"
    "varying highp vec2 vRr3WorldXZ;\n";

// Origin-safe highp->mediump 2D hash & bilinear organic value noise for
// world-space grass-blade & soil/gravel terrain detail (zero sin() drift,
// zero dFdx/dFdy, strict GLSL ES 1.00, safe even 16+ km from world origin!).
// Guarded by the exact opaque lit world preprocessor gate so Mesa skips parsing
// and lowering these helpers on non-terrain basic.fsh variants at boot.
constexpr const char* kBasicWorldNoiseHelper =
    "#if defined(SHADOW_MAP) && !defined(CLOUDS) && !defined(ADD_FOG) && !defined(VERTEX_COLOUR) && !defined(CURRENT_COLOUR) && !defined(ALPHA_MODULATE)\n"
    "mediump float rr3TerrHash(highp vec2 p) {\n"
    "  highp vec3 p3 = fract(vec3(p.xyx) * 0.1031);\n"
    "  p3 += dot(p3, p3.yzx + 33.33);\n"
    "  return float(fract((p3.x + p3.y) * p3.z));\n"
    "}\n"
    "mediump float rr3TerrNoise(highp vec2 p) {\n"
    "  highp vec2 i = floor(p);\n"
    "  highp vec2 f = fract(p);\n"
    "  highp vec2 u = f * f * (3.0 - 2.0 * f);\n"
    "  mediump float a = rr3TerrHash(i);\n"
    "  mediump float b = rr3TerrHash(i + vec2(1.0, 0.0));\n"
    "  mediump float c = rr3TerrHash(i + vec2(0.0, 1.0));\n"
    "  mediump float d = rr3TerrHash(i + vec2(1.0, 1.0));\n"
    "  return mix(mix(a, b, float(u.x)), mix(c, d, float(u.x)), float(u.y));\n"
    "}\n"
    "#endif\n";

// Hero-vehicle and track-asphalt negative mipmap LOD bias for crisp car badges,
// liveries, interior gauges, and tactile road grain (automatically drops to 0.0
// when Stock preset zeros uRr3NextParams). Deliberately NOT applied to track
// world/fence shaders so catchfences and grandstands stay calm without shimmer.
constexpr const char* kStockBiasMacro =
    "#define texture2DWithBias( X, Y ) texture2D( X, Y )";
constexpr const char* kCarBiasMacro =
    "#define texture2DWithBias( X, Y ) texture2D( X, Y, -0.45 * step(0.01, uRr3NextParams.x + uRr3NextParams.y + uRr3NextParams.z + uRr3NextParams.w) )";
constexpr const char* kRoadBiasMacro =
    "#define texture2DWithBias( X, Y ) texture2D( X, Y, -0.42 * step(0.01, uRr3NextParams.x + uRr3NextParams.y + uRr3NextParams.z + uRr3NextParams.w) )";
constexpr const char* kWorldBiasMacro =
    "#define texture2DWithBias( X, Y ) texture2D( X, Y, -0.46 * step(0.01, uRr3NextParams.x + uRr3NextParams.y + uRr3NextParams.z + uRr3NextParams.w) )";

// --- Exact anchors verified against all 1,082 RR3 Switch Ultra shaders ---
constexpr const char* kCarVshEyeAnchor =
    "highp vec3 vertexToEyeModelSpace = normalize( u_EyePosModelSpace - vertexPosition );";
constexpr const char* kCarCubeReadAnchor =
    "lowp vec3 cubeHighRes = textureCube( s_cubeMap, v_CubeRay ).rgb;";
constexpr const char* kCarFresnelReadAnchor =
    "lowp vec4 fresnelTexture = texture2D( s_Texture3, v_EdotN );";
constexpr const char* kCarGroundReflGlassAnchor =
    "float groundReflectionScale = clamp(1.0 + v_ReflectionWorldSpaceYAxis * 2.0, 0.0, 1.0);";
constexpr const char* kCarGroundReflPaintAnchor =
    "float groundReflectionScale = clamp(1.0 + v_ReflectionWorldSpaceYAxis, 0.25, 1.0);";
constexpr const char* kCarPaintAnchor =
    "fragColour.rgb += reflectionpaint*diffuseLightingReduction*paintReduction*fresnelEffect*contrastEffect*groundReflectionScale;";
constexpr const char* kCarSpecMaskAlphaAnchor =
    "fragColour.rgb += (cubeHighRes * fresnelTerm) * (cubeHighRes.g * diffuseTexture.a);";
constexpr const char* kCarDiffuseAnchor =
    "fragColour.rgb *= diffuse;";
constexpr const char* kCarGlassAnchor =
    "fragColour.a += u_GlassFresnelFeedbackScale*cubeHighRes.r*float(gl_FrontFacing);";
constexpr const char* kCarRotorAnchor =
    "fragColour.rgb += clamp(rotorGlow.a-u_RotorGlow.x, 0.0, 1.0) * u_RotorGlow.y * rotorGlow.rgb;";
constexpr const char* kCarSoftShadowAnchor =
    "lowp float shadowMap = dot( texture2DWithBias( s_CarShadowMapTexture, v_ShadowUV ).rgb, u_ShadowChannel );";

constexpr const char* kGroundShadow1Anchor =
    "lowp float shadowColor1raw = dot(texture2DWithBias(s_ShadowTexture0, v_TexCoord0).rgb, u_ShadowChannel0);";
constexpr const char* kGroundShadow2Anchor =
    "lowp float shadowColor2raw = dot(texture2DWithBias(s_ShadowTexture1, v_TexCoord0).rgb, u_ShadowChannel1);";

constexpr const char* kCarInteriorCubeAnchor =
    "lowp vec3 blurredCubeMap = textureCube( s_cubeMap, v_CubeRay ).rgb;";
constexpr const char* kCarInteriorShadow1Anchor =
    "lowp float shadow1 = dot(texture2DWithBias(s_InteriorShadow0, v_TexCoord1).rgb, u_InteriorShadowChannel0);";
constexpr const char* kCarInteriorShadow2Anchor =
    "lowp float shadow2 = dot(texture2DWithBias(s_InteriorShadow1, v_TexCoord1).rgb, u_InteriorShadowChannel1);";
constexpr const char* kCarInteriorLightingStartAnchor =
    "fragColour.rgb *= v_DiffuseColour + u_LightAmbientInteriorColour;";
constexpr const char* kCarInteriorLightingEndAnchor =
    "#ifdef DIFFUSE_LIGHTING";
constexpr const char* kCarInteriorSpecAnchor =
    "fragColour.rgb += specular * shadowModulate * diffuseTexture.g;";

constexpr const char* kRoadDetailGritAnchor =
    "diffuse += (normalMap.a - 0.425) * 0.5;";
constexpr const char* kRoadSpecGritAnchor =
    "specular += ((normalMap.a - 0.425) * 0.65) * lm * lm;";
constexpr const char* kRoadSpecAnchor =
    "fragColour.rgb += specular;";

constexpr const char* kMirrorHemiAnchor =
    "diffuseTexture.rgb += hemiMap * (hemiMask * v_FresnelCoeff);";

constexpr const char* kWorldLightmapAnchor =
    "fragColour.rgb *= getColourFromLightmap( lightMap );";
constexpr const char* kWorldDetailShadowAnchor =
    "fragColour.rgb += (detailMap - 0.5) * lightMap;";
constexpr const char* kWorldDetailPlainAnchor =
    "fragColour.rgb += (detailMap - 0.5);";
constexpr const char* kWorldFogAnchor =
    "#ifdef FOG";

constexpr const char* kFenceDiffuseAnchor =
    "diffuseTexture.rgb *= (v_DiffuseColour + u_LightAmbientColour);";
constexpr const char* kFenceWireEndAnchor =
    "diffuseTexture.rgb *= (v_DiffuseColour + u_LightAmbientColour) * c_fenceScale;";

constexpr const char* kVertexPosAnchor =
    "gl_Position = pos;";
constexpr const char* kFlatVertexPosAnchor =
    "gl_Position = vertexPosition;";
constexpr const char* kFlatFragOutAnchor =
    "gl_FragColor = fragColour;";

constexpr const char* kFlatVaryingDecl =
    "\nvarying highp vec3 v_Rr3FlatPos;\n"
    "varying highp vec4 v_Rr3FlatClip;\n";
constexpr const char* kFlatVshSnippet =
    "  v_Rr3FlatPos = a_Position;\n"
    "  v_Rr3FlatClip = vertexPosition;\n";

// --- Photo Mode Depth of Field (depth_of_field.fsh, 4 passes) ---
// Fixes EA's 2013 Standard-Z assumption against RR3's Reversed-Z 3D scene depth
// buffer (1.0=near, 0.0=far) and upgrades the tiny 3-tap 1.5px blur into a
// branchless, zero-spill, halo-free 9-tap CoC-scaled circular Gaussian bokeh
// pass while preserving stock varyings (0x0a / 0xaaa) and stock PASS_4_COMPOSIT.
constexpr const char* kDofPass1Replacement = R"GLSL(	uniform mediump float uRr3DofReversedZ;

	lowp float calculate_CoC( highp float depth )
	{
		// RR3 renders 3D tracks with Reversed-Z (1.0=near, 0.0=far) while EA's
		// 2013 shader assumed Standard-Z (0.0=near, 1.0=far). Branchless blend.
		highp float denom = mix(depth + u_Proj_33,
								-depth + 0.5 * (1.0 + u_Proj_33),
								uRr3DofReversedZ);
		highp float z = u_Proj_34_Negative / min(denom, -1.0e-5);

		// Reconstruct exact camera-to-car focus distance from the engine's
		// focus planes (near = zFocus + 4m*32, far = zFocus - 57m*32).
		highp float zFocus = mix(u_NearFocusPlane, u_FarFocusPlane, 4.0 / 61.0);
		highp float d = max(-z, 1.0);
		highp float dFocus = max(-zFocus, 64.0);

		// Keep the entire hero vehicle razor-sharp (-3.5m .. +5.0m around
		// car center) with smooth thin-lens photographic bokeh beyond it.
		highp float dFarStart = dFocus + 160.0;
		highp float farCoC = clamp((1.0 - dFarStart / d) * 1.45, 0.0, 1.0);

		highp float dNearStart = max(dFocus - 112.0, 44.0);
		highp float nearCoC = clamp((dNearStart / d - 1.0) * 0.55, 0.0, 0.85);

		highp float stockNear = clamp((z - u_NearFocusPlane) * u_NearFocusFalloffInv, 0.0, 1.0);
		highp float stockFar  = clamp((z - u_FarFocusPlane) * u_FarFocusFalloffInv, 0.0, 1.0);
		return clamp(max(max(farCoC, nearCoC), max(stockNear, stockFar)), 0.0, 1.0);
	}

	void main()
	{
		lowp vec3 colour = texture2D( s_Texture0, v_TexCoord0 ).rgb;
		highp float depth = texture2D( s_Texture1, v_TexCoord0 ).r;
		highp float coc = calculate_CoC( depth );
		gl_FragColor = vec4( colour, coc );
	}

)GLSL";

constexpr const char* kDofBlurReplacement = R"GLSL(	varying lowp vec2 v_TexCoord1;
	varying lowp vec2 v_TexCoord2;

	void main()
	{
		highp vec2 uv0 = v_TexCoord0;
		highp vec4 center = texture2D( TEXTURE, uv0 );
		highp float coc = center.a;

		// Derive exact 1-texel blur axis from (v_TexCoord1 - v_TexCoord2) / 3.0
		// so all 3 stock varyings stay active (matching vert_pass_through.vsh).
		// Straight-line branchless 9-tap isotropic Gaussian (sigma ~8.7px,
		// +/-14.8px full-res support at CoC=1.0).
		highp vec2 stepUV = (vec2(v_TexCoord1) - vec2(v_TexCoord2)) * (0.6167 * coc);
		highp vec2 lo = vec2(0.001, 0.001);
		highp vec2 hi = vec2(0.999, 0.999);

		highp vec3 accum = center.rgb;
		highp float totalW = 1.0;
		highp vec4 s;
		highp float w;

		s = texture2D( TEXTURE, clamp(uv0 + stepUV * 1.0, lo, hi) );
		w = 0.913 * clamp((s.a - 0.02) * 7.143, 0.0, 1.0);
		accum += s.rgb * w;
		totalW += w;

		s = texture2D( TEXTURE, clamp(uv0 - stepUV * 1.0, lo, hi) );
		w = 0.913 * clamp((s.a - 0.02) * 7.143, 0.0, 1.0);
		accum += s.rgb * w;
		totalW += w;

		s = texture2D( TEXTURE, clamp(uv0 + stepUV * 2.0, lo, hi) );
		w = 0.696 * clamp((s.a - 0.02) * 7.143, 0.0, 1.0);
		accum += s.rgb * w;
		totalW += w;

		s = texture2D( TEXTURE, clamp(uv0 - stepUV * 2.0, lo, hi) );
		w = 0.696 * clamp((s.a - 0.02) * 7.143, 0.0, 1.0);
		accum += s.rgb * w;
		totalW += w;

		s = texture2D( TEXTURE, clamp(uv0 + stepUV * 3.0, lo, hi) );
		w = 0.443 * clamp((s.a - 0.02) * 7.143, 0.0, 1.0);
		accum += s.rgb * w;
		totalW += w;

		s = texture2D( TEXTURE, clamp(uv0 - stepUV * 3.0, lo, hi) );
		w = 0.443 * clamp((s.a - 0.02) * 7.143, 0.0, 1.0);
		accum += s.rgb * w;
		totalW += w;

		s = texture2D( TEXTURE, clamp(uv0 + stepUV * 4.0, lo, hi) );
		w = 0.235 * clamp((s.a - 0.02) * 7.143, 0.0, 1.0);
		accum += s.rgb * w;
		totalW += w;

		s = texture2D( TEXTURE, clamp(uv0 - stepUV * 4.0, lo, hi) );
		w = 0.235 * clamp((s.a - 0.02) * 7.143, 0.0, 1.0);
		accum += s.rgb * w;
		totalW += w;

		highp vec3 blurred = accum / totalW;
		#if defined(PASS_3_HORIZONTAL_BLUR)
			// Premultiply final blurred RGB by smooth blend alpha so stock
			// PASS_4_COMPOSIT ((colour * (1 - blur.a)) + blur.rgb) composites
			// cleanly with zero dark fringes on bilinear 960x540 -> 1920x1080 upsample.
			highp float b = clamp((coc - 0.04) * 4.7619, 0.0, 1.0);
			b = b * b * (3.0 - 2.0 * b);
			gl_FragColor = vec4( blurred * b, b );
		#else
			gl_FragColor = vec4( blurred, coc );
		#endif
	}

)GLSL";

// Dark non-metallic satin aero wing / splitter / diffuser shader for flat_colour.fsh.
// Pure GLES 2.0 (zero extensions / zero dFdx/dFdy so Maxwell/NVN compilers stay 100%
// rock-solid). RR3 renders many black painted rear wings (Exterior_mm_chassis) through
// unlit flat_colour.fsh = (0,0,0,1), turning them into flat black cutouts. Using 3D
// car-space radial orientation (v_Rr3FlatPos) & perspective clip coordinates restores
// smooth satin charcoal tonal depth, curved-tip Fresnel sheen, and upper-edge sky catch
// while strictly skipping 2D orthographic UI quads (clip.w == 1.0).
constexpr const char* kFlatAeroSnippet =
    "\nif (uRr3NextParams.x > 0.001) {\n"
    "  mediump float rr3FLuma = dot(fragColour.rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3FIs3d = smoothstep(0.02, 0.25, abs(v_Rr3FlatClip.w - 1.0));\n"
    "  mediump float rr3FIsDark = (1.0 - smoothstep(0.05, 0.16, rr3FLuma)) * rr3FIs3d;\n"
    "  if (rr3FIsDark > 0.001) {\n"
    "    mediump vec3 rr3FDir = normalize(v_Rr3FlatPos + vec3(0.0, 0.0001, 0.0));\n"
    "    // Works across both Y-up and Z-up car sub-meshes; exposes upper aero blades\n"
    "    // while keeping deep underbody chassis pans dark.\n"
    "    mediump float rr3FUp = clamp(max(rr3FDir.y, rr3FDir.z) * 0.85 + 0.35, 0.0, 1.0);\n"
    "    mediump float rr3FSide = clamp(abs(rr3FDir.x), 0.0, 1.0);\n"
    "    mediump vec2 rr3FNdc = v_Rr3FlatClip.xy / max(abs(v_Rr3FlatClip.w), 0.0001);\n"
    "    // Smooth grazing-angle & curvature sweep across the wing width and height\n"
    "    mediump float rr3FSweep = 0.5 + 0.5 * clamp(rr3FDir.x * 1.35 + rr3FNdc.x * 0.45, -1.0, 1.0);\n"
    "    mediump float rr3FRim = pow(rr3FSide, 2.2) * 0.65 + pow(rr3FUp, 2.4) * 0.85;\n"
    "    mediump float rr3FStr = clamp(uRr3NextParams.x * 1.05, 0.0, 0.85);\n"
    "    mediump vec3 rr3FCharcoal = vec3(0.032, 0.034, 0.036) * (0.55 + 0.45 * rr3FUp) * (0.76 + 0.48 * rr3FSweep);\n"
    "    mediump vec3 rr3FSkyEdge = vec3(0.068, 0.072, 0.076) * rr3FRim;\n"
    "    mediump vec3 rr3FAeroCol = fragColour.rgb + (rr3FCharcoal + rr3FSkyEdge) * rr3FStr;\n"
    "    fragColour.rgb = mix(fragColour.rgb, rr3FAeroCol, rr3FIsDark);\n"
    "  }\n"
    "}\n";

// --- GLES 2.0 (#version 100) strict Pseudo-RT & Metal PBR shader injections ---

// 0. Per-pixel curved cubemap reflection + micro-bump reflection bending + per-pixel Fresnel.
// Promotes RR3's 2013 per-vertex cubemap lookup (car.vsh v_CubeRay / v_EdotN) to true
// per-pixel curved normal reflection across hoods, fenders, doors, wheels & windshields,
// sharing the exact u_ModelToWorld / u_SkyRotation uniforms already active in car.vsh
// (zero new active uniforms, 100% stock fallback when uRr3NextParams.x == 0).
constexpr const char* kCarVshViewSnippet =
    "\n#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "  vRr3ViewModel = u_EyePosModelSpace - vertexPosition;\n"
    "#endif\n";

constexpr const char* kCarPerPixelCubeReplacement =
    "lowp vec3 cubeHighRes;\n"
    "mediump float rr3PixOneMinusNV = clamp(v_EdotN.x, 0.0, 1.0);\n"
    "mediump float rr3PixReflY = v_ReflectionWorldSpaceYAxis;\n"
    "mediump float rr3PixHAvg = dot(diffuseTexture.rgb, vec3(0.299, 0.587, 0.114));\n"
    "mediump float rr3PixSlope = 0.0;\n"
    "if (uRr3NextParams.x > 0.001) {\n"
    "  highp vec3 rr3PN = normalize(v_VertexNormalModelSpace);\n"
    "  if (!gl_FrontFacing) { rr3PN = -rr3PN; }\n"
    "  highp vec3 rr3PV = normalize(vRr3ViewModel);\n"
    "  rr3PixOneMinusNV = clamp(1.0 - max(0.0, dot(rr3PV, rr3PN)), 0.0, 1.0);\n"
    "#if !defined(GLASS) && !defined(TIRE_INNER_RADIUS_SCALE) && !defined(ARMS) && !defined(LIGHTS) && !defined(LED_LIGHTS)\n"
    "  mediump float rr3BL = dot(texture2D(s_Texture0, v_TexCoord0 - vec2(0.00055, 0.0)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3BR = dot(texture2D(s_Texture0, v_TexCoord0 + vec2(0.00055, 0.0)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3BD = dot(texture2D(s_Texture0, v_TexCoord0 - vec2(0.0, 0.00055)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3BU = dot(texture2D(s_Texture0, v_TexCoord0 + vec2(0.0, 0.00055)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "  rr3PixHAvg = 0.25 * (rr3BL + rr3BR + rr3BD + rr3BU);\n"
    "  rr3PixSlope = clamp(((rr3BR - rr3BL) + (rr3BU - rr3BD)) * 1.85, -0.28, 0.28);\n"
    "#endif\n"
    "  // Pure Class-A unperturbed per-pixel reflection ray (never bend mirror reflections\n"
    "  // with diffuse DXT luma gradients, keeping sheet-metal reflections dent-free).\n"
    "  highp vec3 rr3PR = reflect(-rr3PV, rr3PN);\n"
    "  highp vec3 rr3PRW = (u_ModelToWorld * vec4(rr3PR, 0.0)).xyz;\n"
    "  rr3PixReflY = normalize(rr3PRW + vec3(0.0, 0.00001, 0.0)).y;\n"
    "  highp mat2 rr3SkyRot = mat2(u_SkyRotation.xy, u_SkyRotation.zw);\n"
    "  rr3PRW.xz = rr3SkyRot * rr3PRW.xz;\n"
    "  rr3PRW.xy = -rr3PRW.xy;\n"
    "  cubeHighRes = textureCube( s_cubeMap, rr3PRW ).rgb;\n"
    "} else {\n"
    "  cubeHighRes = textureCube( s_cubeMap, v_CubeRay ).rgb;\n"
    "}";

constexpr const char* kCarPerPixelFresnelReplacement =
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "lowp vec4 fresnelTexture = texture2D( s_Texture3, (uRr3NextParams.x > 0.001) ? vec2(rr3PixOneMinusNV, 0.0) : v_EdotN );\n"
    "#else\n"
    "lowp vec4 fresnelTexture = texture2D( s_Texture3, v_EdotN );\n"
    "#endif";

constexpr const char* kCarGroundReflGlassReplacement =
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "float groundReflectionScale = clamp(1.0 + rr3PixReflY * 2.0, 0.0, 1.0);\n"
    "#else\n"
    "float groundReflectionScale = clamp(1.0 + v_ReflectionWorldSpaceYAxis * 2.0, 0.0, 1.0);\n"
    "#endif";

constexpr const char* kCarGroundReflPaintReplacement =
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "float groundReflectionScale = clamp(1.0 + rr3PixReflY, 0.25, 1.0);\n"
    "#else\n"
    "float groundReflectionScale = clamp(1.0 + v_ReflectionWorldSpaceYAxis, 0.25, 1.0);\n"
    "#endif";

// 1.0 Rotated-Cross 5-tap PCF Soft Car Shadows (replaces 1-tap hard jagged car shadow map)
constexpr const char* kCarSoftShadowReplacement =
    "lowp float shadowMap = dot( texture2DWithBias( s_CarShadowMapTexture, v_ShadowUV ).rgb, u_ShadowChannel );\n"
    "if (uRr3NextParams.z > 0.001) {\n"
    "  mediump float rr3PcfR = 0.0018 * uRr3NextParams.z;\n"
    "  lowp float rr3ShSum = shadowMap * 2.0\n"
    "    + dot( texture2D( s_CarShadowMapTexture, v_ShadowUV + vec2( rr3PcfR,  rr3PcfR * 0.5) ).rgb, u_ShadowChannel )\n"
    "    + dot( texture2D( s_CarShadowMapTexture, v_ShadowUV + vec2(-rr3PcfR, -rr3PcfR * 0.5) ).rgb, u_ShadowChannel )\n"
    "    + dot( texture2D( s_CarShadowMapTexture, v_ShadowUV + vec2(-rr3PcfR * 0.5,  rr3PcfR) ).rgb, u_ShadowChannel )\n"
    "    + dot( texture2D( s_CarShadowMapTexture, v_ShadowUV + vec2( rr3PcfR * 0.5, -rr3PcfR) ).rgb, u_ShadowChannel );\n"
    "  shadowMap = rr3ShSum * 0.166667;\n"
    "}";

// 1.0b Soft-Penumbra Ground Car Shadow PCF (shadow.fsh, 2 variants)
// Replaces RR3's 1-tap hard-cutout under-car ground shadow mask with a 5-tap
// rotated-cross soft penumbra filter (keeping the under-chassis core deeply
// grounded while feathering the outer shadow silhouette like GT7).
constexpr const char* kGroundShadow1Replacement =
    "lowp float shadowColor1raw = dot(texture2DWithBias(s_ShadowTexture0, v_TexCoord0).rgb, u_ShadowChannel0);\n"
    "if (uRr3NextParams.z > 0.001) {\n"
    "  mediump float rr3ShR1 = 0.0115 * clamp(uRr3NextParams.z, 0.0, 1.2);\n"
    "  lowp float rr3ShC1 = shadowColor1raw;\n"
    "  lowp float rr3ShS1 = rr3ShC1 * 2.0\n"
    "    + dot(texture2D(s_ShadowTexture0, v_TexCoord0 + vec2( rr3ShR1,  rr3ShR1 * 0.48)).rgb, u_ShadowChannel0)\n"
    "    + dot(texture2D(s_ShadowTexture0, v_TexCoord0 + vec2(-rr3ShR1, -rr3ShR1 * 0.48)).rgb, u_ShadowChannel0)\n"
    "    + dot(texture2D(s_ShadowTexture0, v_TexCoord0 + vec2(-rr3ShR1 * 0.48,  rr3ShR1)).rgb, u_ShadowChannel0)\n"
    "    + dot(texture2D(s_ShadowTexture0, v_TexCoord0 + vec2( rr3ShR1 * 0.48, -rr3ShR1)).rgb, u_ShadowChannel0);\n"
    "  shadowColor1raw = mix(rr3ShC1, rr3ShS1 * 0.166667, 0.85);\n"
    "}";

constexpr const char* kGroundShadow2Replacement =
    "lowp float shadowColor2raw = dot(texture2DWithBias(s_ShadowTexture1, v_TexCoord0).rgb, u_ShadowChannel1);\n"
    "if (uRr3NextParams.z > 0.001) {\n"
    "  mediump float rr3ShR2 = 0.0115 * clamp(uRr3NextParams.z, 0.0, 1.2);\n"
    "  lowp float rr3ShC2 = shadowColor2raw;\n"
    "  lowp float rr3ShS2 = rr3ShC2 * 2.0\n"
    "    + dot(texture2D(s_ShadowTexture1, v_TexCoord0 + vec2( rr3ShR2,  rr3ShR2 * 0.48)).rgb, u_ShadowChannel1)\n"
    "    + dot(texture2D(s_ShadowTexture1, v_TexCoord0 + vec2(-rr3ShR2, -rr3ShR2 * 0.48)).rgb, u_ShadowChannel1)\n"
    "    + dot(texture2D(s_ShadowTexture1, v_TexCoord0 + vec2(-rr3ShR2 * 0.48,  rr3ShR2)).rgb, u_ShadowChannel1)\n"
    "    + dot(texture2D(s_ShadowTexture1, v_TexCoord0 + vec2( rr3ShR2 * 0.48, -rr3ShR2)).rgb, u_ShadowChannel1);\n"
    "  shadowColor2raw = mix(rr3ShC2, rr3ShS2 * 0.166667, 0.85);\n"
    "}";

// 1.0c 4-Tap Ultra-Wide Hemisphere-Blurred Interior Cubemap + Shadow UV Clamp
// Completely eliminates sharp unblurred sky/ground horizon streaks (ZERO rr3SharpCube!)
// caused by ENV_MAP_DYNAMIC_BLUR=false so Bentley piano-black/vents/rotary pods & SU7 trim
// never show jagged liquid-chrome faceting, while saving 33% cubemap fetches & GPRs across
// 50-60% of the viewport in Cockpit View! Also clamps s_InteriorShadow0/1 UVs to vec2(0.5)
// for AC v_TexCoord1-tagged interiors (>1.75).
constexpr const char* kCarInteriorCubeReplacement =
    "mediump vec3 rr3CR = normalize(v_CubeRay + vec3(0.0, 0.0001, 0.0));\n"
    "mediump vec3 rr3CT1 = normalize(vec3(-rr3CR.z, 0.0, rr3CR.x + 0.001));\n"
    "lowp vec3 rr3CIrr = textureCube( s_cubeMap, rr3CR ).rgb * 0.24\n"
    "  + textureCube( s_cubeMap, normalize(rr3CR + rr3CT1 * 0.78) ).rgb * 0.28\n"
    "  + textureCube( s_cubeMap, normalize(rr3CR - rr3CT1 * 0.78) ).rgb * 0.28\n"
    "  + textureCube( s_cubeMap, vec3(0.0, -0.85, 0.52) ).rgb * 0.20;\n"
    "mediump float rr3CIrrL = dot(rr3CIrr, vec3(0.299, 0.587, 0.114));\n"
    "lowp vec3 blurredCubeMap = mix(rr3CIrr, vec3(rr3CIrrL), 0.35);\n"
    "{\n"
    "  // Strict soft ceiling <= 0.48 eliminates blinding sky/mercury patches on all cabin surfaces\n"
    "  mediump float rr3CMax = max(blurredCubeMap.r, max(blurredCubeMap.g, blurredCubeMap.b));\n"
    "  if (rr3CMax > 0.38) {\n"
    "    mediump float rr3CEx = rr3CMax - 0.38;\n"
    "    blurredCubeMap *= (0.38 + 0.10 * (rr3CEx / (rr3CEx + 0.22))) / rr3CMax;\n"
    "  }\n"
    "}";

constexpr const char* kCarInteriorShadow1Replacement =
    "mediump vec2 rr3IShUv = (v_TexCoord1.x > 1.75) ? vec2(0.5, 0.5) : v_TexCoord1;\n"
    "lowp float shadow1 = dot(texture2DWithBias(s_InteriorShadow0, rr3IShUv).rgb, u_InteriorShadowChannel0);\n"
    "if (uRr3NextParams.z > 0.001 && v_TexCoord1.x <= 1.75) {\n"
    "  mediump float rr3IntPcfR = 0.0032 * clamp(uRr3NextParams.z, 0.0, 1.2);\n"
    "  lowp float rr3ISh1 = shadow1 * 2.0\n"
    "    + dot(texture2D(s_InteriorShadow0, rr3IShUv + vec2( rr3IntPcfR,  rr3IntPcfR * 0.5)).rgb, u_InteriorShadowChannel0)\n"
    "    + dot(texture2D(s_InteriorShadow0, rr3IShUv + vec2(-rr3IntPcfR, -rr3IntPcfR * 0.5)).rgb, u_InteriorShadowChannel0);\n"
    "  shadow1 = rr3ISh1 * 0.25;\n"
    "}";

constexpr const char* kCarInteriorShadow2Replacement =
    "lowp float shadow2 = dot(texture2DWithBias(s_InteriorShadow1, rr3IShUv).rgb, u_InteriorShadowChannel1);\n"
    "if (uRr3NextParams.z > 0.001 && v_TexCoord1.x <= 1.75) {\n"
    "  mediump float rr3IntPcfR2 = 0.0032 * clamp(uRr3NextParams.z, 0.0, 1.2);\n"
    "  lowp float rr3ISh2 = shadow2 * 2.0\n"
    "    + dot(texture2D(s_InteriorShadow1, rr3IShUv + vec2(-rr3IntPcfR2 * 0.5,  rr3IntPcfR2)).rgb, u_InteriorShadowChannel1)\n"
    "    + dot(texture2D(s_InteriorShadow1, rr3IShUv + vec2( rr3IntPcfR2 * 0.5, -rr3IntPcfR2)).rgb, u_InteriorShadowChannel1);\n"
    "  shadow2 = rr3ISh2 * 0.25;\n"
    "}";

// 1a. Headlight / Taillight Inner Optics (LIGHTS & LED_LIGHTS), Sculpted Directional Car
// PBR Lighting (preserving machined alloy rim brightness on shaded wheels), matte vulcanized
// tires, exterior-visible cabin leather/seats, dark non-metallic aero readability, and
// high-contrast machined aluminum / liquid-chrome PBR for rims, grilles, exhausts & rollcages.
constexpr const char* kCarGiAndMetalSnippet =
    "\n#if defined(LED_LIGHTS)\n"
    "if (uRr3NextParams.x > 0.001 || uRr3NextParams.w > 0.001) {\n"
    "  mediump float rr3OptStr = max(uRr3NextParams.x, uRr3NextParams.w) * smoothstep(0.55, 0.90, diffuseTexture.a);\n"
    "  mediump float rr3OptLuma = dot(diffuseTexture.rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3OptEmit = smoothstep(0.32, 0.78, rr3OptLuma);\n"
    "  fragColour.rgb *= mix(1.0, mix(0.84, 1.12, rr3OptEmit), rr3OptStr);\n"
    "}\n"
    "#endif\n"
    "#if !defined(LIGHTS) && !defined(LED_LIGHTS) && !defined(GLASS)\n"
    "if (uRr3NextParams.z > 0.001) {\n"
    "  mediump float rr3DiffLuma = clamp(dot(diffuse, vec3(0.299, 0.587, 0.114)), 0.0, 1.0);\n"
    "  // Carve dramatic directional sunlit-vs-shaded 3D volume while preserving\n"
    "  // bright machined silver brilliance on shaded-side alloy wheel rims.\n"
    "#if defined(TIRES) && !defined(TIRE_INNER_RADIUS_SCALE)\n"
    "  mediump float rr3Sculpt = mix(0.84, 1.06, smoothstep(0.20, 0.90, rr3DiffLuma));\n"
    "#else\n"
    "  mediump float rr3Sculpt = mix(0.78, 1.03, smoothstep(0.20, 0.90, rr3DiffLuma));\n"
    "#endif\n"
    "  fragColour.rgb *= mix(1.0, rr3Sculpt, clamp(uRr3NextParams.z * 1.15, 0.0, 1.0));\n"
    "}\n"
    "#ifdef TIRE_INNER_RADIUS_SCALE\n"
    "if (uRr3NextParams.x > 0.001 || uRr3NextParams.w > 0.001) {\n"
    "  // Vulcanized rubber tires ONLY (TIRE_INNER_RADIUS_SCALE distinguishes real tires\n"
    "  // from car_flatM black aero wings & car_wheels_* rims that also set #define TIRES)\n"
    "  mediump float rr3TOneMinusNV = clamp(v_EdotN.x, 0.0, 1.0);\n"
    "  mediump float rr3TSheen = pow(max(rr3TOneMinusNV, 0.0001), 4.4) * 0.048 * shadowMap;\n"
    "  fragColour.rgb = fragColour.rgb * 0.90 + vec3(0.76, 0.78, 0.80) * rr3TSheen * max(uRr3NextParams.x, uRr3NextParams.w);\n"
    "}\n"
    "#endif\n"
    "#if !defined(TIRE_INNER_RADIUS_SCALE) && (defined(SINGLE_SPEC) || defined(DOUBLE_SPEC) || defined(SPEC_TEXTURE))\n"
    "if (uRr3NextParams.w > 0.001 || uRr3NextParams.x > 0.001) {\n"
    "  mediump vec3 rr3MBase = diffuseTexture.rgb;\n"
    "  mediump float rr3MMax = max(rr3MBase.r, max(rr3MBase.g, rr3MBase.b));\n"
    "  mediump float rr3MMin = min(rr3MBase.r, min(rr3MBase.g, rr3MBase.b));\n"
    "  mediump float rr3MSat = (rr3MMax - rr3MMin) / (rr3MMax + 0.001);\n"
    "  mediump float rr3MLuma = dot(rr3MBase, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3MNoSat = 1.0 - smoothstep(0.09, 0.20, rr3MSat);\n"
    "  mediump float rr3MNdotH = max(0.0, dot(normal, halfVector));\n"
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "  mediump float rr3MOneMinusNV = rr3PixOneMinusNV;\n"
    "#else\n"
    "  mediump float rr3MOneMinusNV = clamp(v_EdotN.x, 0.0, 1.0);\n"
    "#endif\n"
    "  mediump float rr3MFres = 0.22 + 0.78 * pow(max(rr3MOneMinusNV, 0.0001), 3.0);\n"
    "  mediump vec3 rr3MF0 = mix(vec3(0.84, 0.86, 0.89), rr3MBase * 1.18, 0.45 + 0.35 * rr3MSat);\n"
    "  mediump float rr3MDiffL = clamp(dot(diffuse, vec3(0.299, 0.587, 0.114)), 0.0, 1.0);\n"
    "  mediump float rr3MCavity = smoothstep(0.08, 0.88, shadowMap * (0.30 + 0.70 * rr3MDiffL));\n"
    "#ifdef FOG\n"
    "#ifdef SUN_FOG\n"
    "  mediump vec3 rr3MSkyCol = v_FogColour_Factor.rgb;\n"
    "#else\n"
    "  mediump vec3 rr3MSkyCol = u_FogColour;\n"
    "#endif\n"
    "#else\n"
    "  mediump vec3 rr3MSkyCol = vec3(0.68, 0.73, 0.80);\n"
    "#endif\n"
    "  mediump float rr3MSkyL = dot(rr3MSkyCol, vec3(0.299, 0.587, 0.114));\n"
    "  mediump vec3 rr3MNeutralSky = mix(vec3(rr3MSkyL), rr3MSkyCol, 0.18);\n"
    "#if defined(SPEC_TEXTURE)\n"
    "  mediump vec3 rr3MSpecLight = u_LightSpecularColour;\n"
    "#elif defined(DOUBLE_SPEC)\n"
    "  mediump vec3 rr3MSpecLight = max(v_SpecularColour_Top, v_SpecularColour_Base);\n"
    "#else\n"
    "  mediump vec3 rr3MSpecLight = v_SpecularColour;\n"
    "#endif\n"
    "#ifndef CUBE_MAP\n"
    "  // A. Non-cubemap bare-metal parts: chase-cam rollcage tubing & chassis struts.\n"
    "  // High-contrast cylindrical tube shading (deep underside/crevice AO + neutral\n"
    "  // sky-window crown & slender steel specular) turns low-poly grey bars into metal.\n"
    "  mediump float rr3TubeUp = clamp(normal.y * 0.5 + 0.5, 0.0, 1.0);\n"
    "  mediump float rr3TubeCrown = pow(rr3TubeUp, 2.4);\n"
    "  mediump float rr3CabMetal = smoothstep(0.18, 0.30, rr3MLuma) * (1.0 - smoothstep(0.76, 0.90, rr3MLuma)) * rr3MNoSat * uRr3NextParams.w;\n"
    "  if (rr3CabMetal > 0.001) {\n"
    "    mediump float rr3JointAo = mix(0.32, 1.0, rr3MCavity) * (0.28 + 0.52 * rr3TubeUp);\n"
    "    fragColour.rgb *= mix(1.0, rr3JointAo, rr3CabMetal * 0.88);\n"
    "    mediump float rr3CabTight = pow(max(rr3MNdotH, 0.0001), 72.0) * 2.35;\n"
    "    mediump float rr3CabBroad = pow(max(rr3MNdotH, 0.0001), 16.0) * 0.48;\n"
    "    mediump float rr3CabRim = pow(max(rr3MOneMinusNV, 0.0001), 2.6) * (0.18 + 0.82 * rr3TubeCrown);\n"
    "    mediump vec3 rr3CabSky = mix(vec3(0.05, 0.052, 0.056), rr3MNeutralSky * 1.04 + vec3(0.08, 0.085, 0.092), rr3TubeCrown);\n"
    "    fragColour.rgb += (rr3MF0 * (rr3CabTight + rr3CabBroad) * mix(0.45, 1.0, rr3MCavity) + rr3CabSky * rr3MF0 * (rr3MFres * 0.48 * rr3TubeUp + rr3CabRim * 0.42) * mix(0.38, 1.0, rr3MCavity)) * rr3CabMetal;\n"
    "  }\n"
    "  // A2. Exterior-visible cabin leather seats, headrests, dashboards & stitched bolsters:\n"
    "  // Soft satin leather grazing sheen + sculpted cabin shadow depth (crystal clear behind optical glass!)\n"
    "  mediump float rr3CabLeather = smoothstep(0.04, 0.14, rr3MLuma) * (1.0 - smoothstep(0.28, 0.46, rr3MLuma)) * (1.0 - rr3CabMetal) * uRr3NextParams.w;\n"
    "  if (rr3CabLeather > 0.001) {\n"
    "    mediump float rr3LthSheen = pow(max(rr3MOneMinusNV, 0.0001), 3.0) * (0.28 + 0.72 * rr3TubeUp);\n"
    "    mediump float rr3LthSpec = pow(max(rr3MNdotH, 0.0001), 14.0) * 0.16;\n"
    "    fragColour.rgb *= mix(1.0, mix(0.78, 1.06, rr3MCavity), rr3CabLeather * 0.75);\n"
    "    fragColour.rgb += (rr3MBase * 0.65 + vec3(0.14, 0.14, 0.14)) * (rr3LthSheen * 0.24 + rr3LthSpec) * mix(0.30, 1.0, rr3MCavity) * rr3CabLeather;\n"
    "  }\n"
    "  // B. Non-cubemap dark painted aero / trim: preserve true deep black recesses &\n"
    "  // honeycomb grilles (zero base black-floor lifting!), revealing curved bevels\n"
    "  // purely through neutral dielectric Fresnel sheen & crisp white sun specular.\n"
    "  mediump float rr3NcAeroMask = (1.0 - smoothstep(0.06, 0.18, rr3MLuma)) * (1.0 - smoothstep(0.16, 0.30, rr3MSat));\n"
    "  mediump float rr3NcAero = rr3NcAeroMask * clamp(uRr3NextParams.x, 0.0, 1.0);\n"
    "  if (rr3NcAero > 0.001) {\n"
    "    mediump float rr3AeroFres = pow(max(rr3MOneMinusNV, 0.0001), 3.6);\n"
    "    mediump float rr3AeroSpec = pow(max(rr3MNdotH, 0.0001), 24.0) * 0.24 + pow(max(rr3MNdotH, 0.0001), 88.0) * 0.62;\n"
    "    mediump float rr3AeroLitMask = mix(0.12, 1.0, shadowMap);\n"
    "    fragColour.rgb += (rr3MNeutralSky * (0.18 * rr3AeroFres) + rr3MSpecLight * rr3AeroSpec) * rr3AeroLitMask * rr3NcAero;\n"
    "  }\n"
    "#else\n"
    "  // Cubemap bare-metal parts: artist-mask driven conductor PBR!\n"
    "  // - Wheels & brake calipers (#if TIRES && !TIRE_INNER_RADIUS_SCALE): diffuseTexture.a unlocks\n"
    "  //   true colored metal PBR for gold/bronze/gunmetal/silver rims & painted Brembo calipers.\n"
    "  // - Body-atlas chrome (#if SPEC_MASK_TEXTURE): gated by maskTexture.r & excluded from vinyl decals (maskTexture.g).\n"
    "#if defined(TIRES) && !defined(TIRE_INNER_RADIUS_SCALE)\n"
    "  mediump float rr3WhlAlpha = smoothstep(0.28, 0.65, diffuseTexture.a);\n"
    "  mediump float rr3ChrMetal = max(smoothstep(0.18, 0.28, rr3MLuma) * (1.0 - smoothstep(0.68, 0.82, rr3MLuma)) * rr3MNoSat, rr3WhlAlpha * smoothstep(0.12, 0.28, rr3MLuma) * 0.86) * uRr3NextParams.w;\n"
    "#elif defined(SPEC_MASK_IN_ALPHA)\n"
    "  mediump float rr3AlphaMet = smoothstep(0.32, 0.70, diffuseTexture.a);\n"
    "  mediump float rr3ChrMetal = smoothstep(0.14, 0.26, rr3MLuma) * (1.0 - smoothstep(0.72, 0.86, rr3MLuma)) * max(rr3MNoSat, rr3AlphaMet * 0.86) * uRr3NextParams.w;\n"
    "#elif defined(SPEC_MASK_TEXTURE)\n"
    "  mediump float rr3ChrMetal = smoothstep(0.18, 0.28, rr3MLuma) * (1.0 - smoothstep(0.68, 0.82, rr3MLuma)) * rr3MNoSat * smoothstep(0.20, 0.56, maskTexture.r) * (1.0 - maskTexture.g * 0.85) * uRr3NextParams.w;\n"
    "#else\n"
    "  mediump float rr3ChrMetal = smoothstep(0.18, 0.28, rr3MLuma) * (1.0 - smoothstep(0.68, 0.82, rr3MLuma)) * rr3MNoSat * uRr3NextParams.w;\n"
    "#endif\n"
    "  if (rr3ChrMetal > 0.001) {\n"
    "#if !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "    mediump float rr3ChrRy = rr3PixReflY;\n"
    "#else\n"
    "    mediump float rr3ChrRy = v_ReflectionWorldSpaceYAxis;\n"
    "#endif\n"
    "    mediump float rr3ChrSky = smoothstep(-0.04, 0.08, rr3ChrRy);\n"
    "    mediump float rr3ChrHoriz = exp(-abs(rr3ChrRy - 0.02) * 18.0);\n"
    "    mediump float rr3ChrEnvL = dot(cubeHighRes, vec3(0.299, 0.587, 0.114));\n"
    "    mediump float rr3ChrDayScale = clamp(max(rr3ChrEnvL, rr3MSkyL) * 1.45, 0.08, 1.0);\n"
    "    mediump vec3 rr3ChrEnv = mix(vec3(0.14, 0.145, 0.155) * rr3ChrDayScale, (cubeHighRes * 0.85 + vec3(0.45, 0.47, 0.50) * rr3ChrDayScale) * (0.55 + 0.72 * rr3ChrEnvL), rr3ChrSky) + vec3(0.62, 0.64, 0.66) * rr3ChrDayScale * rr3ChrHoriz;\n"
    "    fragColour.rgb *= mix(1.0, 0.46 * mix(0.65, 1.0, rr3MCavity), rr3ChrMetal * 0.80);\n"
    "    mediump float rr3ChrSpec = pow(max(rr3MNdotH, 0.0001), 110.0) * 2.40 + pow(max(rr3MNdotH, 0.0001), 22.0) * 0.52;\n"
    "    fragColour.rgb += (rr3MSpecLight * rr3MF0 * rr3ChrSpec * mix(0.40, 1.0, rr3MCavity) + rr3ChrEnv * rr3MF0 * rr3MFres * mix(0.48, 1.0, rr3MCavity) * 0.85) * rr3ChrMetal;\n"
    "  }\n"
    "#endif\n"
    "}\n"
    "#endif\n"
    "#endif\n";

// 1b. GT7 / Real Racing Next Candy-Deep Liquid-Mirror Dual-Layer Automotive Clearcoat:
// - Candy lacquer pigment depth: prevents milky white washout on red/orange/blue/green paint!
// - True HDR expansion of RR3's 512x512 live cubemap (dark paddock/trees reflect deep,
//   bright clouds/sky/structures gleam like liquid mercury) with ZERO flat sky wash!
// - True dielectric Schlick Fresnel (F0=0.04, pow 3.6): rich deep paint on center-facing
//   hoods while curved fenders, doors & shoulder creases gleam with 72% liquid mirror +
//   razor-sharp horizon chrome-ribbon + bold dark ground reflection carving lower doors.
// - Paint-tinted metallic flake lobe + blazing pinpoint sun glint + diagonal carbon weave.
constexpr const char* kCarClearcoatSnippet =
    "\n#if !defined(LIGHTS) && !defined(LED_LIGHTS)\n"
    "if (uRr3NextParams.x > 0.001) {\n"
    "#ifdef ALPHA_MODULATE\n"
    "  mediump float rr3Cc = uRr3NextParams.x * clamp(u_AlphaModulate, 0.0, 1.0);\n"
    "#else\n"
    "  mediump float rr3Cc = uRr3NextParams.x;\n"
    "#endif\n"
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "  mediump float rr3OneMinusNV = rr3PixOneMinusNV;\n"
    "  mediump float rr3Ry = clamp(rr3PixReflY, -1.0, 1.0);\n"
    "#else\n"
    "  mediump float rr3OneMinusNV = clamp(v_EdotN.x, 0.0, 1.0);\n"
    "  mediump float rr3Ry = clamp(v_ReflectionWorldSpaceYAxis, -1.0, 1.0);\n"
    "#endif\n"
    "  mediump float rr3Fresnel = 0.04 + 0.96 * pow(max(rr3OneMinusNV, 0.0001), 3.6);\n"
    "#if defined(USE_DIFFUSE_SCALE_FACTOR_FOR_SHADOW)\n"
    "  mediump float rr3CubeUnsh = 1.0 / max(min(u_LightDiffuseScaleFactor + 0.16, 1.0), 0.30);\n"
    "  mediump vec3 rr3RawCube = clamp(cubeHighRes * mix(1.0, rr3CubeUnsh, 0.78), 0.0, 1.45);\n"
    "#else\n"
    "  mediump vec3 rr3RawCube = cubeHighRes;\n"
    "#endif\n"
    "#ifdef FOG\n"
    "#ifdef SUN_FOG\n"
    "  mediump vec3 rr3TrackHoriz = v_FogColour_Factor.rgb;\n"
    "#else\n"
    "  mediump vec3 rr3TrackHoriz = u_FogColour;\n"
    "#endif\n"
    "#else\n"
    "  mediump vec3 rr3TrackHoriz = vec3(0.72, 0.75, 0.80);\n"
    "#endif\n"
    "  mediump float rr3CubeLuma = dot(rr3RawCube, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3SkyLuma = dot(rr3TrackHoriz, vec3(0.299, 0.587, 0.114));\n"
    "  // Pure neutral daylight palette + algebraic HDR expansion of 512x512 live cubemap\n"
    "  mediump vec3 rr3NeutralHoriz = mix(vec3(rr3SkyLuma), rr3TrackHoriz, 0.10);\n"
    "  mediump vec3 rr3NeutralCube = mix(vec3(rr3CubeLuma), rr3RawCube, 0.38);\n"
    "  mediump vec3 rr3HdrCube = rr3NeutralCube * (0.42 + 1.92 * rr3CubeLuma);\n"
    "  mediump float rr3HdrLuma = dot(rr3HdrCube, vec3(0.299, 0.587, 0.114));\n"
    "  // Razor-sharp Bright-HDR-Sky / Gleaming-Horizon-Ribbon / Deep-Dark-Ground split\n"
    "  mediump float rr3SkyBand = smoothstep(-0.015, 0.08, rr3Ry);\n"
    "  mediump float rr3HorizGlow = exp(-abs(rr3Ry - 0.015) * 26.0);\n"
    "  mediump float rr3GroundBand = smoothstep(0.01, -0.20, rr3Ry);\n"
    "  mediump vec3 rr3GroundTone = rr3NeutralCube * 0.07;\n"
    "  mediump vec3 rr3EnvRefl = mix(rr3GroundTone, rr3HdrCube, rr3SkyBand);\n"
    "  mediump float rr3CcDayScale = clamp(max(rr3SkyLuma, rr3CubeLuma) * 1.45, 0.05, 1.0);\n"
    "  rr3EnvRefl += (rr3NeutralHoriz * 0.62 + vec3(0.38, 0.39, 0.40) * rr3CcDayScale) * rr3HorizGlow * rr3CcDayScale;\n"
    "  // Separate pigmented paint from black bumpers/grilles/carbon aero & artist-authored masks\n"
    "  mediump float rr3ALuma = dot(diffuseTexture.rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3AMax = max(diffuseTexture.r, max(diffuseTexture.g, diffuseTexture.b));\n"
    "  mediump float rr3AMin = min(diffuseTexture.r, min(diffuseTexture.g, diffuseTexture.b));\n"
    "  mediump float rr3ASat = (rr3AMax - rr3AMin) / (rr3AMax + 0.001);\n"
    "  mediump float rr3IsDarkAero = (1.0 - smoothstep(0.05, 0.18, rr3ALuma)) * (1.0 - smoothstep(0.16, 0.30, rr3ASat));\n"
    "  mediump float rr3CoatGloss = 1.0;\n"
    "  mediump float rr3DecalMask = 0.0;\n"
    "#ifdef REF_TEXTURE_MASK\n"
    "  rr3CoatGloss *= mix(0.65, 1.0, 1.0 - maskTexture.b);\n"
    "#endif\n"
    "#ifdef SPEC_MASK_TEXTURE\n"
    "  // Artist specular/gloss mask (r) keeps matte plastic vents/seals satin-matte;\n"
    "  // artist vinyl decal mask (g) separates printed wrap decals from metallic base paint!\n"
    "  rr3CoatGloss *= mix(0.26, 1.0, smoothstep(0.08, 0.55, maskTexture.r));\n"
    "  rr3DecalMask = clamp(maskTexture.g, 0.0, 1.0);\n"
    "#endif\n"
    "  // Pure GLES 2.0 4-tap micro-relief heightfield on s_Texture0: carves crisp 3D depth\n"
    "  // into panel shut-lines, honeycomb grilles, side vents, rivets & badges without\n"
    "  // embossing smooth paint or flat vinyl sponsor graphics (reuses per-pixel taps).\n"
    "  mediump float rr3MicroGate = (1.0 - rr3DecalMask * 0.72) * clamp(rr3Cc, 0.0, 1.0);\n"
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "  mediump float rr3HAvg = rr3PixHAvg;\n"
    "  mediump float rr3Slope = rr3PixSlope * rr3MicroGate;\n"
    "#else\n"
    "  mediump float rr3HL = dot(texture2D(s_Texture0, v_TexCoord0 - vec2(0.00055, 0.0)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3HR = dot(texture2D(s_Texture0, v_TexCoord0 + vec2(0.00055, 0.0)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3HD = dot(texture2D(s_Texture0, v_TexCoord0 - vec2(0.0, 0.00055)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3HU = dot(texture2D(s_Texture0, v_TexCoord0 + vec2(0.0, 0.00055)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3HAvg = 0.25 * (rr3HL + rr3HR + rr3HD + rr3HU);\n"
    "  mediump float rr3Slope = clamp(((rr3HR - rr3HL) + (rr3HU - rr3HD)) * 1.85, -0.28, 0.28) * rr3MicroGate;\n"
    "#endif\n"
    "  mediump float rr3SeamGap = clamp((rr3HAvg - rr3ALuma) * 4.8, 0.0, 1.0) * rr3MicroGate;\n"
    "  mediump float rr3Ridge = clamp((rr3ALuma - rr3HAvg) * 3.8, 0.0, 1.0) * rr3MicroGate;\n"
    "  // Carve micro-AO inside recessed panel gaps & grille cavities and suppress mirror sheen in gaps\n"
    "  fragColour.rgb *= (1.0 - 0.34 * rr3SeamGap);\n"
    "  rr3CoatGloss *= (1.0 - 0.65 * rr3SeamGap);\n"
    "  // 0. Subtle photographic lacquer richness (clean vibrant paint, zero muddy darkening!)\n"
    "  mediump vec3 rr3Candy = fragColour.rgb * (vec3(0.78) + 0.26 * fragColour.rgb);\n"
    "  mediump float rr3CandyMask = (1.0 - rr3IsDarkAero) * (1.0 - rr3DecalMask * 0.55) * smoothstep(0.08, 0.34, rr3ASat) * clamp(rr3Cc, 0.0, 1.0);\n"
    "  fragColour.rgb = mix(fragColour.rgb, rr3Candy, rr3CandyMask * 0.55);\n"
    "  // 1. Clean ground reflection gently grounds lower doors without crushing dark inner A-pillars\n"
    "  mediump float rr3GroundDark = rr3GroundBand * (0.36 + 0.64 * rr3Fresnel) * rr3CoatGloss * clamp(rr3Cc * 1.15, 0.0, 1.0);\n"
    "  fragColour.rgb *= mix(1.0, 0.84, rr3GroundDark * (1.0 - 0.55 * rr3IsDarkAero));\n"
    "  // Daytime cabin bounce floor on downward/inward-facing roof & A-pillar shells (LOD_A_INT_BODY_mm_ext)\n"
    "  if ((!gl_FrontFacing || rr3Ry < -0.15) && rr3CcDayScale > 0.30) {\n"
    "    fragColour.rgb = max(fragColour.rgb, (diffuseTexture.rgb * 0.26 + vec3(0.068, 0.070, 0.074)) * rr3CcDayScale);\n"
    "  }\n"
    "  // 2. Physical dielectric Schlick clearcoat: zero milky wash on straight-on hoods,\n"
    "  //    crisp HDR cubemap peaks + razor horizon ribbon + 72% grazing liquid mirror!\n"
    "  mediump float rr3PeakMask = smoothstep(0.35, 1.20, rr3HdrLuma);\n"
    "  mediump float rr3VinylReflScale = mix(1.0, 0.78, rr3DecalMask);\n"
    "  mediump float rr3PaintReflect = clamp((0.04 + 0.14 * rr3PeakMask + 0.24 * rr3HorizGlow + 0.68 * rr3Fresnel) * rr3CoatGloss * rr3VinylReflScale * clamp(rr3Cc * 1.20, 0.0, 1.05), 0.0, 0.72);\n"
    "  mediump float rr3AeroReflect = clamp((0.01 + 0.14 * rr3HorizGlow + 0.42 * rr3Fresnel) * rr3CoatGloss * rr3Cc, 0.0, 0.40);\n"
    "  mediump float rr3Blend = mix(rr3PaintReflect, rr3AeroReflect, rr3IsDarkAero);\n"
    "#if defined(SINGLE_SPEC) || defined(DOUBLE_SPEC) || defined(SPEC_TEXTURE)\n"
    "  mediump float rr3DarkGate = mix(1.0, mix(0.16, 1.0, shadowMap), rr3IsDarkAero);\n"
    "#else\n"
    "  mediump float rr3DarkGate = 1.0;\n"
    "#endif\n"
    "  fragColour.rgb = fragColour.rgb * (1.0 - rr3Blend * 0.52) + rr3EnvRefl * rr3Blend * rr3DarkGate;\n"
    "#if defined(SINGLE_SPEC) || defined(DOUBLE_SPEC) || defined(SPEC_TEXTURE)\n"
    "  // 3. Dual-lobe specular + micro-bevel normal perturbation: artist metallic flake\n"
    "  //    (dampened under printed vinyl decals, pearlescent-tinted by COLOURED_FRESNEL)\n"
    "  //    + blazing pinpoint clearcoat sun glint + sunlit grille/seam bevel highlight.\n"
    "  mediump float rr3CcNdotH = clamp(dot(normal, halfVector) + rr3Slope * 0.12, 0.0, 1.0);\n"
    "#ifdef COLOURED_FRESNEL\n"
    "  mediump vec3 rr3FlakeTint = mix(diffuseTexture.rgb, fresnelTerm, 0.42 * (1.0 - rr3DecalMask));\n"
    "#else\n"
    "  mediump vec3 rr3FlakeTint = diffuseTexture.rgb;\n"
    "#endif\n"
    "  mediump float rr3Flake = pow(max(rr3CcNdotH, 0.0001), 24.0) * 0.48 * rr3CoatGloss * (1.0 - rr3IsDarkAero) * (1.0 - rr3DecalMask * 0.82);\n"
    "  mediump float rr3CcTight = pow(max(rr3CcNdotH, 0.0001), 210.0) * 2.45 * rr3CoatGloss;\n"
    "  mediump float rr3CarbonWeave = 0.84 + 0.16 * sin((v_TexCoord0.x + v_TexCoord0.y) * 900.0);\n"
    "  mediump float rr3AeroSatin = (pow(max(rr3CcNdotH, 0.0001), 28.0) * 0.28 + pow(max(rr3CcNdotH, 0.0001), 110.0) * 0.95) * rr3CarbonWeave;\n"
    "  mediump float rr3BevelGlint = rr3Ridge * (0.09 + 0.14 * rr3IsDarkAero) * rr3CcNdotH * rr3CcNdotH;\n"
    "#if defined(SPEC_TEXTURE)\n"
    "  mediump vec3 rr3CcLightSpec = u_LightSpecularColour;\n"
    "#elif defined(DOUBLE_SPEC)\n"
    "  mediump vec3 rr3CcLightSpec = max(v_SpecularColour_Top, v_SpecularColour_Base);\n"
    "#else\n"
    "  mediump vec3 rr3CcLightSpec = v_SpecularColour;\n"
    "#endif\n"
    "  mediump float rr3CcSpecL = clamp(dot(rr3CcLightSpec, vec3(0.3333)) * 1.35, 0.12, 1.15);\n"
    "  mediump vec3 rr3CcSpecCol = mix(rr3CcLightSpec, vec3(1.0, 0.992, 0.975) * rr3CcSpecL, 0.25);\n"
    "  fragColour.rgb += (rr3FlakeTint * rr3Flake * rr3CcSpecL + rr3CcSpecCol * (mix(rr3CcTight, rr3AeroSatin, rr3IsDarkAero) + rr3BevelGlint)) * mix(0.18, 1.0, shadowMap) * rr3Cc;\n"
    "#endif\n"
    "}\n"
    "#endif\n";

// 1b-alt. Dark painted trim / splitters / wings on car_flatM & SPEC_MASK_IN_ALPHA
// cubemap shaders (strictly skips real rubber tires via TIRE_INNER_RADIUS_SCALE and ARMS).
// Preserves true deep black grilles & bumpers (ZERO lifted grey/blue floor!) while
// giving lit curved dark surfaces crisp neutral Fresnel sheen and white specular edges.
constexpr const char* kCarSpecMaskAeroSnippet =
    "\n#if !defined(TIRE_INNER_RADIUS_SCALE) && !defined(ARMS) && !defined(LIGHTS) && !defined(LED_LIGHTS)\n"
    "if (uRr3NextParams.x > 0.001) {\n"
    "  mediump float rr3SaLuma = dot(diffuseTexture.rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3SaMax = max(diffuseTexture.r, max(diffuseTexture.g, diffuseTexture.b));\n"
    "  mediump float rr3SaMin = min(diffuseTexture.r, min(diffuseTexture.g, diffuseTexture.b));\n"
    "  mediump float rr3SaSat = (rr3SaMax - rr3SaMin) / (rr3SaMax + 0.001);\n"
    "  mediump float rr3SaAeroMask = (1.0 - smoothstep(0.06, 0.18, rr3SaLuma)) * (1.0 - smoothstep(0.16, 0.30, rr3SaSat));\n"
    "#ifdef ALPHA_MODULATE\n"
    "  mediump float rr3SaAero = rr3SaAeroMask * clamp(uRr3NextParams.x * clamp(u_AlphaModulate, 0.0, 1.0), 0.0, 1.0);\n"
    "#else\n"
    "  mediump float rr3SaAero = rr3SaAeroMask * clamp(uRr3NextParams.x, 0.0, 1.0);\n"
    "#endif\n"
    "  if (rr3SaAero > 0.001) {\n"
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "    mediump float rr3SaOneMinusNV = rr3PixOneMinusNV;\n"
    "#else\n"
    "    mediump float rr3SaOneMinusNV = clamp(v_EdotN.x, 0.0, 1.0);\n"
    "#endif\n"
    "    mediump float rr3SaFres = pow(max(rr3SaOneMinusNV, 0.0001), 3.6);\n"
    "#if defined(USE_DIFFUSE_SCALE_FACTOR_FOR_SHADOW)\n"
    "    mediump float rr3SaUnsh = 1.0 / max(min(u_LightDiffuseScaleFactor + 0.18, 1.0), 0.34);\n"
    "    mediump vec3 rr3SaCube = clamp(cubeHighRes * mix(1.0, rr3SaUnsh, 0.65), 0.0, 1.25);\n"
    "#else\n"
    "    mediump vec3 rr3SaCube = cubeHighRes;\n"
    "#endif\n"
    "    mediump float rr3SaCubeL = dot(rr3SaCube, vec3(0.299, 0.587, 0.114));\n"
    "    mediump vec3 rr3SaNeutralRefl = mix(vec3(rr3SaCubeL), rr3SaCube, 0.35);\n"
    "#if defined(SINGLE_SPEC) || defined(DOUBLE_SPEC) || defined(SPEC_TEXTURE)\n"
    "    mediump float rr3SaLit = mix(0.14, 1.0, shadowMap);\n"
    "    mediump float rr3SaNdotH = max(0.0, dot(normal, halfVector));\n"
    "    mediump float rr3SaSpec = pow(max(rr3SaNdotH, 0.0001), 28.0) * 0.24 + pow(max(rr3SaNdotH, 0.0001), 92.0) * 0.62;\n"
    "#if defined(SPEC_TEXTURE)\n"
    "    mediump vec3 rr3SaLightSpec = u_LightSpecularColour;\n"
    "#elif defined(DOUBLE_SPEC)\n"
    "    mediump vec3 rr3SaLightSpec = max(v_SpecularColour_Top, v_SpecularColour_Base);\n"
    "#else\n"
    "    mediump vec3 rr3SaLightSpec = v_SpecularColour;\n"
    "#endif\n"
    "    fragColour.rgb += (rr3SaNeutralRefl * (0.28 * rr3SaFres) + rr3SaLightSpec * rr3SaSpec) * rr3SaLit * rr3SaAero;\n"
    "#else\n"
    "    fragColour.rgb += rr3SaNeutralRefl * (0.22 * rr3SaFres) * rr3SaAero;\n"
    "#endif\n"
    "  }\n"
    "}\n"
    "#endif\n";

// 1c. Car Windshields, Side Windows & Crystal Headlight Covers — Zero-Fog Optical Glass.
// Preserves 100% real 512x512 cubemap clouds & crystal transparency so cabin leather seats,
// embroidered headrests, rollcages, and inner headlight projectors shine cleanly through,
// while adding crisp HDR cloud-peak sparkle, steep grazing glass-edge Fresnel & sun glints.
// ZERO uniform fog-sky sheet and ZERO flat alpha veil (fixes Aston Martin frosted glass/headlight!).
constexpr const char* kCarGlassSnippet =
    "\nif (uRr3NextParams.x > 0.001) {\n"
    "  mediump float rr3GStr = clamp(uRr3NextParams.x, 0.0, 1.0);\n"
    "  mediump float rr3GFront = float(gl_FrontFacing);\n"
    "#if defined(CUBE_MAP) && !defined(SPHERICAL_CUBE_MAP_BLUR)\n"
    "  mediump float rr3GOneMinusNV = rr3PixOneMinusNV;\n"
    "  mediump float rr3GUp = clamp(1.0 + rr3PixReflY * 2.0, 0.0, 1.0);\n"
    "#else\n"
    "  mediump float rr3GOneMinusNV = clamp(v_EdotN.x, 0.0, 1.0);\n"
    "  mediump float rr3GUp = clamp(1.0 + v_ReflectionWorldSpaceYAxis * 2.0, 0.0, 1.0);\n"
    "#endif\n"
    "  mediump float rr3GFres = pow(max(rr3GOneMinusNV, 0.0001), 4.2);\n"
    "#if defined(USE_DIFFUSE_SCALE_FACTOR_FOR_SHADOW)\n"
    "  mediump float rr3GUnsh = 1.0 / max(min(u_LightDiffuseScaleFactor + 0.16, 1.0), 0.30);\n"
    "  mediump vec3 rr3GRawCube = clamp(cubeHighRes * mix(1.0, rr3GUnsh, 0.72), 0.0, 1.45);\n"
    "#else\n"
    "  mediump vec3 rr3GRawCube = cubeHighRes;\n"
    "#endif\n"
    "  mediump float rr3GCubeL = dot(rr3GRawCube, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3GPeak = smoothstep(0.38, 0.90, rr3GCubeL) * rr3GUp;\n"
    "  mediump vec3 rr3GOptRefl = mix(vec3(rr3GCubeL), rr3GRawCube, 0.58) * (0.75 + 1.15 * rr3GPeak);\n"
    "  fragColour.rgb += rr3GOptRefl * (0.14 * rr3GPeak + 0.44 * rr3GFres) * rr3GFront * rr3GStr;\n"
    "  // Subtle physical interior-side windshield glass presence (gl_FrontFacing == false)\n"
    "  mediump float rr3GBack = (1.0 - rr3GFront) * rr3GStr;\n"
    "  mediump float rr3GIntFres = 0.04 + 0.16 * rr3GFres;\n"
    "  fragColour.rgb += (rr3GOptRefl * 0.42 + vec3(0.03, 0.045, 0.05) * clamp(rr3GCubeL * 1.2, 0.08, 1.0)) * rr3GIntFres * rr3GBack;\n"
    "#if defined(SINGLE_SPEC) || defined(DOUBLE_SPEC) || defined(SPEC_TEXTURE)\n"
    "  mediump float rr3GNdotH = max(0.0, dot(normal, halfVector));\n"
    "  mediump float rr3GSun = pow(max(rr3GNdotH, 0.0001), 210.0) * 2.25 * mix(0.35, 1.0, shadowMap);\n"
    "#if defined(SPEC_TEXTURE)\n"
    "  mediump vec3 rr3GLightSpec = u_LightSpecularColour;\n"
    "#elif defined(DOUBLE_SPEC)\n"
    "  mediump vec3 rr3GLightSpec = max(v_SpecularColour_Top, v_SpecularColour_Base);\n"
    "#else\n"
    "  mediump vec3 rr3GLightSpec = v_SpecularColour;\n"
    "#endif\n"
    "  fragColour.rgb += rr3GLightSpec * rr3GSun * rr3GFront * rr3GStr;\n"
    "  fragColour.a += rr3GSun * 0.34 * rr3GFront * rr3GStr;\n"
    "#endif\n"
    "  fragColour.a = clamp(fragColour.a + (0.09 * rr3GPeak + 0.18 * rr3GFres) * rr3GFront * rr3GStr + (0.035 + 0.095 * rr3GFres) * rr3GBack, 0.0, 0.52);\n"
    "}\n";

// 1d. Inner-Wheel Brake Discs & Glowing Carbon-Ceramic / Steel Rotors (ROTOR_GLOW, 18 variants)
constexpr const char* kCarRotorSnippet =
    "\nif (uRr3NextParams.w > 0.001) {\n"
    "  mediump float rr3RotHeat = clamp(rotorGlow.a - u_RotorGlow.x, 0.0, 1.0) * u_RotorGlow.y;\n"
    "  mediump float rr3RotLuma = dot(diffuseTexture.rgb, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3RotDisk = smoothstep(0.14, 0.34, rr3RotLuma) * (1.0 - smoothstep(0.68, 0.86, rr3RotLuma));\n"
    "  fragColour.rgb += vec3(0.86, 0.88, 0.92) * rr3RotDisk * (0.08 + 0.26 * clamp(v_EdotN.x, 0.0, 1.0)) * uRr3NextParams.w;\n"
    "  fragColour.rgb += vec3(1.45, 0.56, 0.14) * rr3RotHeat * rr3RotHeat * uRr3NextParams.w * 0.75;\n"
    "}\n";

// 2. Car Interior / Cockpit PBR Material Dispatch (car_interior.fsh, 3 variants):
//   - Ultra-wide lobe-blurred irradiance ONLY (ZERO sharp cubemap on any class!)
//     so piano-black, vents, rotary pods & trim strips never show liquid-chrome glare.
//   - AC v_TexCoord1 PBR contract (u1 > 1.75): discrete material classes 2.5..8.5
//     with strict reflection ceilings (5.5<=0.11, 6.5<=0.15, 7.5<=0.25) and daytime
//     indirect cabin bounce preventing pitch-black #000000 A-pillars & headliners.
//   - Self-emissive 8.5 applied post-shadow; dark rich Night cabins with zero grey lift.
constexpr const char* kCarInteriorMetalSnippet =
    "  highp vec3 normal = normalize( v_VertexNormalModelSpace );\n"
    "  highp vec3 halfVector = normalize( v_HalfVectorModelSpace );\n"
    "  highp float ndoth = max( 0.0, dot( normal, halfVector ) );\n"
    "  highp float rr3INdotH = ndoth;\n"
    "  ndoth = clamp( ndoth * ndoth, 0.1, 0.999 );\n"
    "  lowp vec3 specular = u_LightSpecularColour * texture2D( s_Texture4, vec2( ndoth, 0.0 ) ).rgb;\n"
    "  mediump vec3 rr3IBase = diffuseTexture.rgb;\n"
    "  mediump vec3 rr3ILight = v_DiffuseColour + u_LightAmbientInteriorColour;\n"
    "  mediump float rr3ILightL = clamp(dot(rr3ILight, vec3(0.299, 0.587, 0.114)), 0.0, 1.5);\n"
    "  mediump float rr3ISunL = clamp(dot(u_LightSpecularColour, vec3(0.299, 0.587, 0.114)), 0.0, 1.2);\n"
    "#ifdef USE_SH_LIGHTING\n"
    "  // Night tracks: keep rich dark atmosphere with zero milky-grey cabin wash\n"
    "  mediump float rr3IDayBounce = 0.0;\n"
    "  mediump vec3 rr3IBounceFloor = mix(vec3(0.045), vec3(0.14), clamp(rr3ILightL, 0.0, 1.0));\n"
    "  mediump float rr3INightSheen = 0.45;\n"
    "#else\n"
    "  // Daytime tracks: indirect dash/road bounce reveals dark charcoal A-pillar & headliner form (no #000000 holes!)\n"
    "  mediump float rr3IDayBounce = clamp(max(rr3ISunL, rr3ILightL), 0.20, 1.0);\n"
    "  mediump vec3 rr3IBounceFloor = mix(vec3(0.18), vec3(0.44, 0.45, 0.47), rr3IDayBounce);\n"
    "  mediump float rr3INightSheen = 1.0;\n"
    "#endif\n"
    "  mediump vec3 rr3ILightBal = max(rr3ILight, rr3IBounceFloor);\n"
    "  mediump float rr3IShadow = clamp(shadowModulate, 0.0, 1.0);\n"
    "#ifndef USE_SH_LIGHTING\n"
    "  rr3IShadow = mix(mix(0.46, 0.62, clamp(uRr3NextParams.z, 0.0, 1.0)), 1.0, rr3IShadow);\n"
    "#endif\n"
    "  mediump float rr3IOneMinusNV = clamp(v_EdotN.x, 0.0, 1.0);\n"
    "  mediump float rr3ITubeUp = clamp(normal.y * 0.5 + 0.5, 0.0, 1.0);\n"
    "  mediump float rr3IFresD = 0.04 + 0.96 * pow(max(rr3IOneMinusNV, 0.0001), 4.0);\n"
    "  mediump float rr3IFresM = 0.20 + 0.80 * pow(max(rr3IOneMinusNV, 0.0001), 3.0);\n"
    "  mediump float rr3IEnvScale = clamp(v_CubeReflectionModulate, 0.0, 1.0) * mix(0.40, 1.0, rr3IShadow);\n"
    "  mediump float rr3IPbrStr = mix(0.65, 1.0, clamp(uRr3NextParams.w, 0.0, 1.0));\n"
    "  mediump float rr3IEmissiveMask = 0.0;\n"
    "  mediump vec3 rr3IEmissiveCol = vec3(0.0);\n"
    "  mediump float rr3IGauge = 0.0;\n"
    "  mediump float rr3ILeather = 0.0;\n"
    "  mediump float rr3ICarbon = 1.0;\n"
    "  if (v_TexCoord1.x > 1.75) {\n"
    "    mediump float rr3MatU = v_TexCoord1.x;\n"
    "    mediump float rr3MatV = clamp(v_TexCoord1.y, 0.0, 1.0);\n"
    "    if (rr3MatU < 3.0) {\n"
    "      // 2.5: Matte Alcantara / fabric / headliner / A-pillar / rubber (zero sky wash, readable charcoal form)\n"
    "      fragColour.rgb = rr3IBase * rr3ILightBal;\n"
    "      fragColour.rgb += blurredCubeMap * rr3IFresD * rr3IEnvScale * 0.024;\n"
    "      fragColour.rgb += rr3IBase * pow(max(rr3IOneMinusNV, 0.0001), 3.4) * (0.08 + 0.06 * rr3ITubeUp) * rr3ILightL * rr3INightSheen * rr3IPbrStr;\n"
    "      fragColour.rgb += u_LightSpecularColour * pow(max(rr3INdotH, 0.0001), 10.0) * (0.020 + 0.015 * rr3MatV) * rr3IShadow;\n"
    "      fragColour.rgb = max(fragColour.rgb, (rr3IBase * 0.42 + vec3(0.082, 0.084, 0.088)) * rr3IDayBounce);\n"
    "    } else if (rr3MatU < 4.0) {\n"
    "      // 3.5: Grain leather / stitched dash / steering wheel / bolsters\n"
    "      rr3ILeather = 1.0;\n"
    "      fragColour.rgb = rr3IBase * rr3ILightBal;\n"
    "      fragColour.rgb += blurredCubeMap * rr3IFresD * rr3IEnvScale * (0.042 + 0.020 * rr3MatV);\n"
    "      mediump float rr3ILthSheen = pow(max(rr3IOneMinusNV, 0.0001), 3.2) * (0.30 + 0.70 * rr3ITubeUp);\n"
    "      fragColour.rgb += (rr3IBase * 0.58 + vec3(0.028)) * rr3ILthSheen * 0.12 * rr3ILightL * rr3INightSheen * rr3IPbrStr;\n"
    "      fragColour.rgb += u_LightSpecularColour * (pow(max(rr3INdotH, 0.0001), 18.0) * (0.065 + 0.045 * rr3MatV) + pow(max(rr3INdotH, 0.0001), 44.0) * 0.040) * rr3IShadow * rr3IPbrStr;\n"
    "      fragColour.rgb = max(fragColour.rgb, (rr3IBase * 0.38 + vec3(0.068, 0.070, 0.074)) * rr3IDayBounce);\n"
    "    } else if (rr3MatU < 5.0) {\n"
    "      // 4.5: Satin plastic / matte or satin carbon trim (weave ONLY when v1 > 0.5)\n"
    "      rr3ICarbon = (rr3MatV > 0.5) ? (0.88 + 0.12 * sin((v_TexCoord0.x + v_TexCoord0.y) * 900.0)) : 1.0;\n"
    "      fragColour.rgb = rr3IBase * rr3ILightBal;\n"
    "      fragColour.rgb += blurredCubeMap * rr3IFresD * rr3IEnvScale * mix(0.060, 0.090, rr3MatV);\n"
    "      fragColour.rgb += u_LightSpecularColour * (pow(max(rr3INdotH, 0.0001), 28.0) * 0.11 + pow(max(rr3INdotH, 0.0001), 64.0) * 0.075) * rr3ICarbon * rr3IShadow * rr3IPbrStr;\n"
    "      fragColour.rgb = max(fragColour.rgb, (rr3IBase * 0.34 + vec3(0.058, 0.060, 0.064)) * rr3IDayBounce);\n"
    "    } else if (rr3MatU < 6.0) {\n"
    "      // 5.5: Gloss piano-black / varnished wood clearcoat (soft blurred env <= 0.11, ZERO sharp mirror!)\n"
    "      fragColour.rgb = rr3IBase * rr3ILightBal * mix(1.0, 0.90, rr3IPbrStr);\n"
    "      mediump float rr3IGlossF = rr3IFresD * rr3IEnvScale;\n"
    "      fragColour.rgb += blurredCubeMap * rr3IGlossF * (0.075 + 0.035 * rr3MatV) * rr3IPbrStr;\n"
    "      fragColour.rgb += u_LightSpecularColour * (pow(max(rr3INdotH, 0.0001), 96.0) * (0.28 + 0.14 * rr3MatV) + pow(max(rr3INdotH, 0.0001), 24.0) * 0.060) * rr3IShadow * rr3IPbrStr;\n"
    "    } else if (rr3MatU < 7.0) {\n"
    "      // 6.5: Brushed / anodized aluminum / satin metal (soft blurred env <= 0.15, ZERO jagged glare)\n"
    "      mediump vec3 rr3IF0 = mix(vec3(0.74, 0.76, 0.78), rr3IBase * 1.08, 0.55);\n"
    "      fragColour.rgb = rr3IBase * rr3ILightBal * 0.68;\n"
    "      fragColour.rgb += blurredCubeMap * rr3IF0 * rr3IFresM * rr3IEnvScale * (0.11 + 0.04 * rr3MatV) * rr3IPbrStr;\n"
    "      fragColour.rgb += u_LightSpecularColour * rr3IF0 * (pow(max(rr3INdotH, 0.0001), 28.0) * 0.30 + pow(max(rr3INdotH, 0.0001), 10.0) * 0.10) * rr3IShadow * rr3IPbrStr;\n"
    "    } else if (rr3MatU < 8.0) {\n"
    "      // 7.5: Polished chrome / bright bezel / vents (pure wide-blurred env <= 0.25, peak <= 0.55, ZERO mercury faceting!)\n"
    "      mediump vec3 rr3IF0 = mix(vec3(0.84, 0.86, 0.88), rr3IBase * 1.10, 0.45);\n"
    "      fragColour.rgb = rr3IBase * rr3ILightBal * 0.54;\n"
    "      fragColour.rgb += blurredCubeMap * rr3IF0 * rr3IFresM * rr3IEnvScale * (0.17 + 0.08 * rr3MatV) * rr3IPbrStr;\n"
    "      fragColour.rgb += u_LightSpecularColour * rr3IF0 * (pow(max(rr3INdotH, 0.0001), 84.0) * 0.46 + pow(max(rr3INdotH, 0.0001), 22.0) * 0.12) * rr3IShadow * rr3IPbrStr;\n"
    "      mediump float rr3IChrPk = max(fragColour.r, max(fragColour.g, fragColour.b));\n"
    "      if (rr3IChrPk > 0.55) {\n"
    "        mediump float rr3IChrEx = rr3IChrPk - 0.55;\n"
    "        fragColour.rgb *= (0.55 + 0.22 * (rr3IChrEx / (rr3IChrEx + 0.32))) / rr3IChrPk;\n"
    "      }\n"
    "    } else {\n"
    "      // 8.5: Self-emissive OLED / infotainment display / gauge cluster / lit button\n"
    "      rr3IGauge = 1.0;\n"
    "      rr3IEmissiveMask = 1.0;\n"
    "      mediump float rr3IEmitGain = mix(0.76, 1.02, rr3MatV) * mix(0.88, 1.00, clamp(rr3ILightL, 0.0, 1.0));\n"
    "      mediump vec3 rr3IAntiGlare = blurredCubeMap * rr3IFresD * rr3IEnvScale * 0.025;\n"
    "      rr3IEmissiveCol = clamp(rr3IBase * rr3IEmitGain + rr3IAntiGlare, 0.0, 0.95);\n"
    "      fragColour.rgb = rr3IEmissiveCol;\n"
    "    }\n"
    "  } else {\n"
    "    // Stock RR3 & legacy untagged AC safe fallback (ultra-wide blurred env, zero night milky wash)\n"
    "    fragColour.rgb = rr3IBase * rr3ILightBal;\n"
    "    fragColour.rgb += blurredCubeMap * fresnelTerm * rr3IEnvScale * mix(0.24, 0.11, clamp(uRr3NextParams.w, 0.0, 1.0));\n"
    "    fragColour.rgb += specular * rr3IShadow * diffuseTexture.g * 0.38;\n"
    "    if (uRr3NextParams.w > 0.001) {\n"
    "      mediump float rr3IMax = max(rr3IBase.r, max(rr3IBase.g, rr3IBase.b));\n"
    "      mediump float rr3IMin = min(rr3IBase.r, min(rr3IBase.g, rr3IBase.b));\n"
    "      mediump float rr3ISat = (rr3IMax - rr3IMin) / (rr3IMax + 0.001);\n"
    "      mediump float rr3ILuma = dot(rr3IBase, vec3(0.299, 0.587, 0.114));\n"
    "      mediump float rr3ICavity = smoothstep(0.06, 0.88, rr3IShadow);\n"
    "      rr3ILeather = (1.0 - smoothstep(0.28, 0.48, rr3ILuma)) * uRr3NextParams.w;\n"
    "      mediump float rr3ILthSheen = pow(max(rr3IOneMinusNV, 0.0001), 3.2) * (0.28 + 0.72 * rr3ITubeUp);\n"
    "      mediump float rr3ILthSpec = pow(max(rr3INdotH, 0.0001), 24.0) * 0.12;\n"
    "      fragColour.rgb += (rr3IBase * 0.50 + vec3(0.028)) * rr3ILthSheen * 0.13 * rr3ILightL * rr3INightSheen * rr3ILeather;\n"
    "      fragColour.rgb += u_LightSpecularColour * rr3ILthSpec * rr3ICavity * rr3ILeather;\n"
    "      rr3IGauge = smoothstep(0.55, 0.78, rr3ISat) * smoothstep(0.36, 0.66, rr3ILuma) * uRr3NextParams.w;\n"
    "    }\n"
    "    fragColour.rgb = max(fragColour.rgb, (rr3IBase * 0.34 + vec3(0.058, 0.060, 0.064)) * rr3IDayBounce);\n"
    "  }\n"
    "#ifndef USE_SH_LIGHTING\n"
    "  if (uRr3NextParams.z > 0.001) {\n"
    "    mediump float rr3InCav = smoothstep(0.08, 0.88, rr3IShadow);\n"
    "    fragColour.rgb *= mix(1.0, mix(0.92, 1.05, rr3InCav), clamp(uRr3NextParams.z * 0.85, 0.0, 1.0));\n"
    "  }\n"
    "  fragColour.rgb *= rr3IShadow;\n"
    "  // Apply post-shadow daytime sRGB cabin bounce so dark charcoal A-pillars, headliners & piano-black trim\n"
    "  // read with crisp ~35-45/255 form in Day (Night USE_SH_LIGHTING remains 100% untouched!)\n"
    "  if (rr3IEmissiveMask < 0.5) {\n"
    "    if (v_TexCoord1.x <= 1.75 || v_TexCoord1.x < 5.0) {\n"
    "      fragColour.rgb = max(fragColour.rgb, (rr3IBase * 0.26 + vec3(0.082, 0.084, 0.088)) * rr3IDayBounce);\n"
    "    } else if (v_TexCoord1.x < 6.0) {\n"
    "      fragColour.rgb = max(fragColour.rgb, (rr3IBase * 0.18 + vec3(0.056, 0.058, 0.062)) * rr3IDayBounce);\n"
    "    }\n"
    "  }\n"
    "#endif\n"
    "  if (rr3IEmissiveMask > 0.5) {\n"
    "    fragColour.rgb = rr3IEmissiveCol;\n"
    "  } else if (rr3IGauge > 0.001) {\n"
    "    fragColour.rgb += rr3IBase * 0.18 * rr3IGauge;\n"
    "  }\n";

// 3. Track asphalt modern sunlit-vs-shaded PBR contrast + tactile aggregate micro-relief,
// world-locked road wear scratches, rubber grooves, live surface variation (Tarmac /
// Rally Gravel-Dirt / Concrete / Snow) & non-clipping overcast cloud-mirror puddles.
constexpr const char* kRoadNextSnippet =
    "\n#if defined(DETAIL)\n"
    "if (uRr3NextParams.z > 0.001) {\n"
    "  mediump float rr3LmLuma = clamp(dot(lm, vec3(0.299, 0.587, 0.114)), 0.0, 1.0);\n"
    "  mediump float rr3RoadContrast = mix(0.90, 1.06, smoothstep(0.18, 0.84, rr3LmLuma));\n"
    "  fragColour.rgb *= mix(1.0, rr3RoadContrast, clamp(uRr3NextParams.z * 0.95, 0.0, 1.0));\n"
    "}\n"
    "if (uRr3SurfaceParams.z > 0.01) {\n"
    "  // World-locked road micro-details: tire-rubber wear grooves, hairline tar cracks,\n"
    "  // fine stone/chassis wear scratches & live per-segment surface adaptation\n"
    "  // (exact 2*pi wrap on calcDetailMapCoordVec 8.0-tile quanta -> zero swimming!)\n"
    "  mediump vec2 rr3WearPc = v_DetailMapCoord * 0.78539816;\n"
    "  mediump float rr3Surf = uRr3SurfaceParams.x;\n"
    "  mediump float rr3IsGravel = step(0.5, rr3Surf) * step(rr3Surf, 1.5);\n"
    "  mediump float rr3IsDirt = step(1.5, rr3Surf) * step(rr3Surf, 2.5);\n"
    "  mediump float rr3IsLoose = clamp(rr3IsGravel + rr3IsDirt, 0.0, 1.0);\n"
    "  mediump float rr3IsConc = step(3.5, rr3Surf) * step(rr3Surf, 4.5);\n"
    "  mediump float rr3IsSnow = step(4.5, rr3Surf);\n"
    "  mediump float rr3IsTarmac = clamp(1.0 - rr3IsLoose - rr3IsConc - rr3IsSnow, 0.0, 1.0);\n"
    "  if (rr3IsTarmac > 0.01) {\n"
    "    mediump float rr3Groove = 0.5 + 0.5 * sin(rr3WearPc.x * 2.0 + sin(rr3WearPc.y) * 0.55);\n"
    "    mediump float rr3CrackZone = smoothstep(0.26, 0.74, sin(rr3WearPc.x + rr3WearPc.y) * cos(rr3WearPc.x - rr3WearPc.y * 2.0));\n"
    "    mediump float rr3CrackLine = 1.0 - smoothstep(0.0, 0.068, abs(sin(rr3WearPc.x * 4.0 + sin(rr3WearPc.y * 5.0) * 1.15)));\n"
    "    mediump float rr3ScratchZone = smoothstep(0.42, 0.84, cos(rr3WearPc.x * 3.0 - rr3WearPc.y * 2.0));\n"
    "    mediump float rr3Scratch = (1.0 - smoothstep(0.0, 0.048, abs(sin(rr3WearPc.x * 9.0 + rr3WearPc.y + sin(rr3WearPc.y * 3.0) * 0.35)))) * rr3ScratchZone;\n"
    "    fragColour.rgb *= mix(0.94, 1.03, rr3Groove);\n"
    "    fragColour.rgb *= (1.0 - rr3CrackLine * rr3CrackZone * 0.19 * rr3IsTarmac);\n"
    "    fragColour.rgb += vec3(0.032, 0.033, 0.035) * rr3Scratch * rr3IsTarmac * (1.0 - uRr3NextParams.y * 0.60);\n"
    "  }\n"
    "  if (rr3IsLoose > 0.01) {\n"
    "    // Rally loose gravel / dirt pebble micro-grain, tire ruts & warm earthy modulation\n"
    "    mediump float rr3Pebble = sin(rr3WearPc.x * 11.0 + sin(rr3WearPc.y * 9.0)) * cos(rr3WearPc.y * 11.0 - cos(rr3WearPc.x * 7.0));\n"
    "    mediump float rr3Rut = 0.5 + 0.5 * sin(rr3WearPc.x * 3.0 + sin(rr3WearPc.y) * 0.4);\n"
    "    mediump vec3 rr3LooseTint = mix(vec3(1.06, 0.99, 0.90), vec3(1.12, 0.92, 0.76), rr3IsDirt);\n"
    "    fragColour.rgb = fragColour.rgb * mix(vec3(1.0), rr3LooseTint * (0.88 + 0.16 * rr3Rut + 0.08 * rr3Pebble), rr3IsLoose * 0.65);\n"
    "  } else if (rr3IsConc > 0.01) {\n"
    "    // Concrete expansion-joint slabs & brushed mineral variation\n"
    "    mediump float rr3Joint = 1.0 - smoothstep(0.0, 0.052, abs(sin(rr3WearPc.y * 2.0)));\n"
    "    fragColour.rgb *= (1.0 - rr3Joint * 0.14 * rr3IsConc);\n"
    "  } else if (rr3IsSnow > 0.01) {\n"
    "    // Frost-dusted rally snow grain\n"
    "    mediump float rr3Spark = smoothstep(0.75, 0.98, sin(rr3WearPc.x * 13.0) * cos(rr3WearPc.y * 13.0));\n"
    "    fragColour.rgb = mix(fragColour.rgb, fragColour.rgb * vec3(0.95, 0.99, 1.06) + vec3(0.06, 0.08, 0.11) * rr3Spark, rr3IsSnow * 0.55);\n"
    "  }\n"
    "}\n"
    "#endif\n"
    "#if defined(SPEC) && defined(PER_PIXEL_SPEC)\n"
    "if (uRr3NextParams.z > 0.001) {\n"
    "  mediump float rr3DryVdotN = clamp(dot(normal, vertToEyeModelSpace), 0.0, 1.0);\n"
    "  mediump float rr3DrySheen = pow(max(1.0 - rr3DryVdotN, 0.0001), 4.8) * 0.11;\n"
    "  mediump float rr3MicroGlint = pow(max(dot(normal, halfVec), 0.0001), 36.0) * 0.16;\n"
    "#ifdef DETAIL\n"
    "  mediump float rr3DryVis = clamp(dot(lightMap, vec3(0.3333)) * 1.45, 0.14, 1.0) * (0.48 + 0.52 * normalMap.a);\n"
    "#else\n"
    "  mediump float rr3DryVis = 0.75;\n"
    "#endif\n"
    "  mediump float rr3DryLooseDamp = 1.0 - 0.55 * step(0.5, uRr3SurfaceParams.x) * step(uRr3SurfaceParams.x, 2.5);\n"
    "#ifdef NIGHT\n"
    "  fragColour.rgb += u_LightSpecularColour * (rr3DrySheen + rr3MicroGlint) * rr3DryVis * rr3DryLooseDamp * uRr3NextParams.z * 0.40;\n"
    "#else\n"
    "  fragColour.rgb += mix(u_LightSpecularColour, vec3(0.96, 0.95, 0.93), 0.35) * (rr3DrySheen + rr3MicroGlint) * rr3DryVis * rr3DryLooseDamp * uRr3NextParams.z;\n"
    "#endif\n"
    "}\n"
    "if (uRr3NextParams.y > 0.001) {\n"
    "  mediump float rr3Wet = uRr3NextParams.y;\n"
    "  mediump float rr3WetSq = rr3Wet * rr3Wet;\n"
    "  mediump float rr3LooseWet = step(0.5, uRr3SurfaceParams.x) * step(uRr3SurfaceParams.x, 2.5);\n"
    "#ifdef DETAIL\n"
    "  // Scale-invariant, zero-swimming organic rain puddles locked to v_DetailMapCoord\n"
    "  // (period 8.0 detail tiles -> exact 2*pi wrap on calcDetailMapCoordVec quanta boundaries!)\n"
    "  mediump vec2 rr3Pc = v_DetailMapCoord * 0.78539816;\n"
    "  mediump float rr3PdlWave = sin(rr3Pc.x + cos(rr3Pc.y) * 1.35) * cos(rr3Pc.y - sin(rr3Pc.x) * 1.25);\n"
    "  mediump float rr3PdlDet = sin(rr3Pc.x * 2.0 - rr3Pc.y * 2.0 + 0.8) * 0.42 + cos(rr3Pc.x * 3.0 + rr3Pc.y * 2.0) * 0.24;\n"
    "  mediump float rr3RoadFlat = smoothstep(0.76, 0.92, normal.y);\n"
    "  mediump float rr3Puddle = smoothstep(-0.06, 0.36, rr3PdlWave + rr3PdlDet + (0.48 - normalMap.a) * 0.52) * (1.0 - 0.62 * rr3LooseWet) * rr3RoadFlat;\n"
    "  mediump float rr3PdlCloud = 0.5 + 0.5 * sin(rr3Pc.x + rr3Pc.y) * cos(rr3Pc.x - rr3Pc.y * 2.0);\n"
    "  mediump float rr3ShadowVis = clamp(dot(lightMap, vec3(0.3333)) * 1.45, 0.18, 1.0);\n"
    "  // Standing water fills coarse asphalt pores so puddles read glassy-smooth against gritty wet tarmac\n"
    "  fragColour.rgb = max(fragColour.rgb - vec3((normalMap.a - 0.425) * 0.46 * rr3Puddle * rr3Wet), vec3(0.02));\n"
    "#else\n"
    "  mediump float rr3RoadFlat = smoothstep(0.76, 0.92, normal.y);\n"
    "  mediump float rr3Puddle = 0.55 * (1.0 - 0.62 * rr3LooseWet) * rr3RoadFlat;\n"
    "  mediump float rr3PdlCloud = 0.55;\n"
    "  mediump float rr3ShadowVis = 1.0;\n"
    "#endif\n"
    "  // High-contrast rain tarmac: deep soaked wet charcoal outside puddles vs luminous overcast cloud pools inside puddles\n"
    "  mediump float rr3Darken = mix(1.0, mix(0.46, 0.30, rr3Puddle), rr3Wet * 0.94);\n"
    "  fragColour.rgb *= rr3Darken;\n"
    "  mediump vec3 rr3WetN = normalize(mix(normal, vec3(0.0, 1.0, 0.0), rr3Wet * (0.22 + 0.78 * rr3Puddle)));\n"
    "  mediump float rr3VdotN = clamp(dot(rr3WetN, vertToEyeModelSpace), 0.0, 1.0);\n"
    "  mediump float rr3RoadFres = mix(0.05 + 0.95 * pow(max(1.0 - rr3VdotN, 0.0001), 3.6), 0.40 + 0.60 * pow(max(1.0 - rr3VdotN, 0.0001), 1.9), rr3Puddle);\n"
    "  mediump vec3 rr3Refl = reflect(-vertToEyeModelSpace, rr3WetN);\n"
    "#ifdef FOG\n"
    "#ifdef SUN_FOG\n"
    "  mediump vec3 rr3Horizon = v_FogColour;\n"
    "#else\n"
    "  mediump vec3 rr3Horizon = u_FogColour;\n"
    "#endif\n"
    "#else\n"
    "  mediump vec3 rr3Horizon = vec3(0.66, 0.70, 0.76);\n"
    "#endif\n"
    "  mediump float rr3HorizL = dot(rr3Horizon, vec3(0.299, 0.587, 0.114));\n"
    "  mediump vec3 rr3NeutralRoadSky = mix(vec3(rr3HorizL), rr3Horizon, 0.24);\n"
    "  mediump float rr3DaySkyGate = clamp(rr3HorizL * 1.45, 0.08, 1.0);\n"
    "  // Rich overcast cloud-gradient puddle reflections (~155..220/255, ZERO flat #FFFFFF snow clipping!)\n"
    "  mediump vec3 rr3OvercastPool = mix(vec3(0.46, 0.52, 0.60), vec3(0.68, 0.74, 0.82), rr3PdlCloud) * rr3DaySkyGate;\n"
    "  mediump vec3 rr3ClearPool = (rr3NeutralRoadSky * mix(1.06, 0.84, clamp(rr3Refl.y * 1.4, 0.0, 1.0)) + vec3(0.10, 0.12, 0.15) * rr3DaySkyGate);\n"
    "  mediump vec3 rr3SkyRefl = mix(rr3ClearPool, rr3OvercastPool, clamp(uRr3SurfaceParams.y * 0.78, 0.0, 0.78)) * (0.76 + 0.24 * rr3ShadowVis);\n"
    "  mediump float rr3ReflMask = 0.08 + 0.92 * rr3Puddle;\n"
    "  fragColour.rgb = mix(fragColour.rgb, rr3SkyRefl, clamp(rr3RoadFres * rr3ReflMask * rr3WetSq * 0.82, 0.0, 0.74));\n"
    "  mediump float rr3WetSpecTight = pow(max(dot(rr3WetN, halfVec), 0.0001), mix(42.0, 140.0, rr3Puddle)) * (0.32 + 0.95 * rr3Puddle);\n"
    "  mediump float rr3WetSpecBroad = pow(max(dot(rr3WetN, halfVec), 0.0001), 22.0) * (0.10 + 0.24 * rr3Puddle);\n"
    "  fragColour.rgb += u_LightSpecularColour * (rr3WetSpecTight + rr3WetSpecBroad) * rr3Wet * rr3ShadowVis * (1.0 - 0.55 * rr3LooseWet);\n"
    "  // Soft anti-clip highlight shoulder keeps standing puddles rich liquid-silver (<= 224/255), never blown-out snow\n"
    "  mediump float rr3WetPk = max(fragColour.r, max(fragColour.g, fragColour.b));\n"
    "  if (rr3WetPk > 0.78) {\n"
    "    mediump float rr3WetEx = rr3WetPk - 0.78;\n"
    "    fragColour.rgb *= (0.78 + 0.11 * (rr3WetEx / (rr3WetEx + 0.22))) / rr3WetPk;\n"
    "  }\n"
    "}\n"
    "#ifdef NIGHT\n"
    "{\n"
    "  // Prevent night bumper-cam headlight cones from hard-clipping pure #FFFFFF\n"
    "  mediump float rr3NPeak = max(fragColour.r, max(fragColour.g, fragColour.b));\n"
    "  if (rr3NPeak > 0.78) {\n"
    "    mediump float rr3NEx = rr3NPeak - 0.78;\n"
    "    fragColour.rgb *= (0.78 + 0.17 * (rr3NEx / (rr3NEx + 0.24))) / rr3NPeak;\n"
    "  }\n"
    "}\n"
    "#endif\n"
    "#elif defined(DETAIL)\n"
    "if (uRr3NextParams.y > 0.001) {\n"
    "  mediump float rr3WetNS = uRr3NextParams.y;\n"
    "  mediump float rr3LooseNS = step(0.5, uRr3SurfaceParams.x) * step(uRr3SurfaceParams.x, 2.5);\n"
    "  mediump vec2 rr3PcNS = v_DetailMapCoord * 0.78539816;\n"
    "  mediump float rr3PdlWaveNS = sin(rr3PcNS.x + cos(rr3PcNS.y) * 1.35) * cos(rr3PcNS.y - sin(rr3PcNS.x) * 1.25);\n"
    "  mediump float rr3PdlDetNS = sin(rr3PcNS.x * 2.0 - rr3PcNS.y * 2.0 + 0.8) * 0.42 + cos(rr3PcNS.x * 3.0 + rr3PcNS.y * 2.0) * 0.24;\n"
    "  mediump float rr3PdlNS = smoothstep(-0.06, 0.36, rr3PdlWaveNS + rr3PdlDetNS + (0.48 - normalMap.a) * 0.52) * (1.0 - 0.62 * rr3LooseNS);\n"
    "  mediump float rr3PdlCloudNS = 0.5 + 0.5 * sin(rr3PcNS.x + rr3PcNS.y) * cos(rr3PcNS.x - rr3PcNS.y * 2.0);\n"
    "  fragColour.rgb = max(fragColour.rgb - vec3((normalMap.a - 0.425) * 0.44 * rr3PdlNS * rr3WetNS), vec3(0.02));\n"
    "  fragColour.rgb *= mix(1.0, mix(0.46, 0.30, rr3PdlNS), rr3WetNS * 0.92);\n"
    "  mediump float rr3DayNS = clamp(dot(lm, vec3(0.3333)) * 0.85, 0.08, 1.0);\n"
    "  mediump vec3 rr3SkyNS = mix(vec3(0.50, 0.56, 0.64), vec3(0.70, 0.75, 0.82), rr3PdlCloudNS) * rr3DayNS;\n"
    "  fragColour.rgb = mix(fragColour.rgb, rr3SkyNS, clamp((0.06 + 0.56 * rr3PdlNS) * rr3WetNS * rr3WetNS, 0.0, 0.64));\n"
    "}\n"
    "#endif\n";

// 4. Trackside reflective glass / grandstands hemisphere reflection boost
constexpr const char* kMirrorHemiSnippet =
    "\nif (uRr3NextParams.x > 0.001) {\n"
    "  mediump float rr3HL = dot(hemiMap, vec3(0.299, 0.587, 0.114));\n"
    "  diffuseTexture.rgb += hemiMap * (0.35 + 0.85 * rr3HL) * hemiMask * (0.25 + 0.75 * v_FresnelCoeff) * uRr3NextParams.x * 0.45;\n"
    "}\n";

// 5a. World / track buildings, grandstands, grass & barriers directional sunlight PBR
// (golden sunlit key vs rich cool-shaded shadow troughs inside baked lightmaps ONLY,
// giving 2013 track environments real photographic daylight volume without tinting cars/asphalt)
constexpr const char* kWorldGiSnippet =
    "\nif (uRr3NextParams.z > 0.001) {\n"
    "  mediump vec3 rr3WLm = getColourFromLightmap( lightMap );\n"
    "  mediump float rr3WLuma = clamp(dot(rr3WLm, vec3(0.299, 0.587, 0.114)), 0.0, 1.0);\n"
    "  mediump vec3 rr3WSculpt = mix(vec3(0.88, 0.90, 0.93), vec3(1.05, 1.03, 0.99), smoothstep(0.16, 0.84, rr3WLuma));\n"
    "  fragColour.rgb *= mix(vec3(1.0), rr3WSculpt, clamp(uRr3NextParams.z * 0.95, 0.0, 1.0));\n"
    "}\n";

// 3a. Preserve full tactile RR3 asphalt micro-grain (100% razor-sharp road aggregate!)
constexpr const char* kRoadDetailGritCalm =
    "diffuse += (normalMap.a - 0.425) * mix(0.50, 0.52, step(0.01, uRr3NextParams.x + uRr3NextParams.y + uRr3NextParams.z + uRr3NextParams.w));";
constexpr const char* kRoadSpecGritCalm =
    "specular += ((normalMap.a - 0.425) * mix(0.65, 0.68, step(0.01, uRr3NextParams.x + uRr3NextParams.y + uRr3NextParams.z + uRr3NextParams.w))) * lm * lm;";

// 5c. Keep track curbs, concrete barriers, sponsors & grandstands crisp and tactile
constexpr const char* kWorldDetailShadowCalm =
    "fragColour.rgb += (detailMap - 0.5) * lightMap * mix(1.0, 0.95, step(0.01, uRr3NextParams.x + uRr3NextParams.y + uRr3NextParams.z + uRr3NextParams.w));";
constexpr const char* kWorldDetailPlainCalm =
    "fragColour.rgb += (detailMap - 0.5) * mix(1.0, 0.95, step(0.01, uRr3NextParams.x + uRr3NextParams.y + uRr3NextParams.z + uRr3NextParams.w));";

// 5b. Track World Guardrails, Building Architecture Relief/Windows & AC Track Surface PBR
// Uses vRr3ViewDir.w (isHorizontal from a_Normal.y when REQUIRE_Normal) + strictly below-eye
// gating + world-space vRr3WorldXZ so vertical tire walls & grandstand walls NEVER get puddles
// while buildings gain crisp facade relief + architectural glass reflections and AC roads get
// isotropic world-space puddles, scratches & live rally gravel/dirt surface shading!
constexpr const char* kWorldMetalSnippet =
    "\n#if defined(SHADOW_MAP) && !defined(CLOUDS) && !defined(ADD_FOG) && !defined(VERTEX_COLOUR) && !defined(CURRENT_COLOUR) && !defined(ALPHA_MODULATE)\n"
    "if (uRr3NextParams.w > 0.001 || uRr3NextParams.z > 0.001 || uRr3NextParams.y > 0.001) {\n"
    "  mediump vec3 rr3WBase = diffuseTexture.rgb;\n"
    "  mediump float rr3WMax = max(rr3WBase.r, max(rr3WBase.g, rr3WBase.b));\n"
    "  mediump float rr3WMin = min(rr3WBase.r, min(rr3WBase.g, rr3WBase.b));\n"
    "  mediump float rr3WSat = (rr3WMax - rr3WMin) / (rr3WMax + 0.001);\n"
    "  mediump float rr3WLum = dot(rr3WBase, vec3(0.299, 0.587, 0.114));\n"
    "  mediump float rr3WOpaque = smoothstep(0.45, 0.85, diffuseTexture.a);\n"
    "  mediump float rr3Dx = 0.0;\n"
    "  mediump float rr3Dy = 0.0;\n"
    "  mediump float rr3WGrad = 0.0;\n"
    "#ifdef FOG\n"
    "  if (v_FogFactor < 0.55) {\n"
    "    mediump float rr3Lx = dot(texture2D(s_Texture0, v_TexCoord0 + vec2(0.0014, 0.0)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "    mediump float rr3Ly = dot(texture2D(s_Texture0, v_TexCoord0 + vec2(0.0, 0.0014)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "    rr3Dx = rr3Lx - rr3WLum;\n"
    "    rr3Dy = rr3Ly - rr3WLum;\n"
    "    rr3WGrad = clamp(length(vec2(rr3Dx, rr3Dy)) * 5.8, 0.0, 1.0);\n"
    "  }\n"
    "#else\n"
    "  {\n"
    "    mediump float rr3Lx = dot(texture2D(s_Texture0, v_TexCoord0 + vec2(0.0014, 0.0)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "    mediump float rr3Ly = dot(texture2D(s_Texture0, v_TexCoord0 + vec2(0.0, 0.0014)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "    rr3Dx = rr3Lx - rr3WLum;\n"
    "    rr3Dy = rr3Ly - rr3WLum;\n"
    "    rr3WGrad = clamp(length(vec2(rr3Dx, rr3Dy)) * 5.8, 0.0, 1.0);\n"
    "  }\n"
    "#endif\n"
    "  mediump vec3 rr3WV = normalize(vRr3ViewDir.xyz);\n"
    "  mediump vec3 rr3WH = normalize(vRr3HalfVec);\n"
    "  // vRr3ViewDir.w carries raw upward normal Y (0..1): strict flat-road puddle gate\n"
    "  // (rr3Horiz >= 0.84..0.96) + organic terrain slope gate (rr3TerrSlope >= 0.35..0.75).\n"
    "  mediump float rr3Horiz = smoothstep(0.84, 0.96, vRr3ViewDir.w);\n"
    "  mediump float rr3TerrSlope = smoothstep(0.35, 0.75, vRr3ViewDir.w);\n"
    "  mediump float rr3BelowEye = smoothstep(0.015, 0.075, rr3WV.y);\n"
    "#ifdef FOG\n"
    "  mediump float rr3WDistFade = clamp(1.0 - v_FogFactor * 1.4, 0.18, 1.0);\n"
    "#ifdef SUN_FOG\n"
    "  mediump vec3 rr3WSky = v_FogColour;\n"
    "#else\n"
    "  mediump vec3 rr3WSky = u_FogColour;\n"
    "#endif\n"
    "#else\n"
    "  mediump float rr3WDistFade = 1.0;\n"
    "#ifdef NIGHT\n"
    "  mediump vec3 rr3WSky = vec3(0.08, 0.10, 0.15);\n"
    "#else\n"
    "  mediump vec3 rr3WSky = vec3(0.74, 0.77, 0.82);\n"
    "#endif\n"
    "#endif\n"
    "#ifdef NIGHT\n"
    "  mediump float rr3WVis = clamp(dot(fragColour.rgb, vec3(0.3333)) * 1.60, 0.08, 1.0);\n"
    "#else\n"
    "  mediump float rr3WVis = clamp(dot(fragColour.rgb, vec3(0.3333)) * 1.50, 0.28, 1.0);\n"
    "#endif\n"
    "  // 1. Galvanized steel / aluminum guardrails, posts & grandstand trusses\n"
    "  mediump float rr3WMetal = smoothstep(0.24, 0.34, rr3WLum) * (1.0 - smoothstep(0.56, 0.68, rr3WLum)) * (1.0 - smoothstep(0.08, 0.18, rr3WSat)) * rr3WOpaque;\n"
    "  if (rr3WMetal > 0.01 && uRr3NextParams.w > 0.001) {\n"
    "    mediump float rr3WStr = rr3WMetal * smoothstep(0.18, 0.48, rr3WGrad) * rr3WDistFade * uRr3NextParams.w;\n"
    "    mediump vec3 rr3BumpN = normalize(vec3(-rr3Dx * 4.5, 0.88, -rr3Dy * 4.5));\n"
    "    mediump float rr3WNdotH = max(0.0, dot(rr3BumpN, rr3WH));\n"
    "    mediump float rr3WNdotV = clamp(abs(dot(rr3BumpN, rr3WV)), 0.0, 1.0);\n"
    "    mediump float rr3WFres = 0.18 + 0.82 * pow(max(1.0 - rr3WNdotV, 0.0001), 3.0);\n"
    "    mediump float rr3WSpec = pow(max(rr3WNdotH, 0.0001), 36.0) * 0.90 + pow(max(rr3WNdotH, 0.0001), 10.0) * 0.24;\n"
    "    mediump vec3 rr3WF0 = mix(vec3(0.84, 0.86, 0.88), rr3WBase * 1.12, 0.45);\n"
    "    fragColour.rgb *= mix(1.0, 0.88, rr3WStr * 0.45);\n"
    "    fragColour.rgb += (rr3WF0 * rr3WSpec * 0.54 + rr3WSky * rr3WF0 * rr3WFres * 0.26) * rr3WVis * rr3WStr;\n"
    "  }\n"
    "  // 2. Horizontal AC track asphalt/gravel/concrete roads ONLY (3-layer wall exclusion:\n"
    "  //    rr3Horiz from a_Normal.y + rr3BelowEye + low facade gradient -> ZERO vertical tire-wall puddles!)\n"
    "  mediump float rr3WAsph = smoothstep(0.03, 0.12, rr3WLum) * (1.0 - smoothstep(0.36, 0.52, rr3WLum)) * (1.0 - smoothstep(0.14, 0.26, rr3WSat)) * rr3WOpaque * rr3Horiz * rr3BelowEye * (1.0 - smoothstep(0.20, 0.42, rr3WGrad));\n"
    "  if (rr3WAsph > 0.02) {\n"
    "    mediump vec2 rr3WPos = vRr3WorldXZ * 0.03125;\n"
    "    mediump float rr3WSurf = uRr3SurfaceParams.x;\n"
    "    mediump float rr3WLoose = step(0.5, rr3WSurf) * step(rr3WSurf, 2.5);\n"
    "    mediump float rr3WConc = step(3.5, rr3WSurf) * step(rr3WSurf, 4.5);\n"
    "    mediump float rr3ANdotV = clamp(rr3WV.y, 0.0, 1.0);\n"
    "    mediump float rr3AFres = pow(max(1.0 - rr3ANdotV, 0.0001), 4.2);\n"
    "    mediump float rr3ASpec = pow(max(rr3WH.y, 0.0001), 36.0) * 0.14;\n"
    "    // World-space tarmac cracks/wear scratches & rally gravel/concrete variation (zero UV stretching!)\n"
    "    if (uRr3SurfaceParams.z > 0.01) {\n"
    "      mediump float rr3ACrackZ = smoothstep(0.28, 0.74, sin(rr3WPos.x * 0.32 + rr3WPos.y * 0.28) * cos(rr3WPos.x * 0.24 - rr3WPos.y * 0.36));\n"
    "      mediump float rr3ACrack = (1.0 - smoothstep(0.0, 0.065, abs(sin(rr3WPos.x * 1.4 + sin(rr3WPos.y * 1.7) * 1.1)))) * rr3ACrackZ;\n"
    "      mediump float rr3AScr = (1.0 - smoothstep(0.0, 0.048, abs(sin(rr3WPos.x * 3.1 + rr3WPos.y * 0.45)))) * smoothstep(0.45, 0.85, cos(rr3WPos.x * 0.9 - rr3WPos.y * 0.7));\n"
    "      fragColour.rgb *= (1.0 - rr3ACrack * 0.16 * rr3WAsph * (1.0 - rr3WLoose));\n"
    "      fragColour.rgb += vec3(0.026) * rr3AScr * rr3WAsph * (1.0 - rr3WLoose) * (1.0 - uRr3NextParams.y * 0.60);\n"
    "      if (rr3WLoose > 0.5) {\n"
    "        mediump float rr3APeb = sin(rr3WPos.x * 4.5) * cos(rr3WPos.y * 4.5);\n"
    "        fragColour.rgb *= mix(1.0, 0.94 + 0.08 * rr3APeb, rr3WAsph);\n"
    "      } else if (rr3WConc > 0.5) {\n"
    "        mediump float rr3AJnt = 1.0 - smoothstep(0.0, 0.048, abs(sin(rr3WPos.y * 0.78)));\n"
    "        fragColour.rgb *= (1.0 - rr3AJnt * 0.12 * rr3WAsph);\n"
    "      }\n"
    "    }\n"
    "#ifdef NIGHT\n"
    "    mediump float rr3AVis = clamp(dot(fragColour.rgb, vec3(0.3333)) * 1.60, 0.08, 1.0);\n"
    "    fragColour.rgb += rr3WSky * (rr3ASpec + rr3AFres * 0.09) * rr3AVis * rr3WAsph * (1.0 - 0.5 * rr3WLoose) * uRr3NextParams.z;\n"
    "#else\n"
    "    mediump float rr3AVis = 1.0;\n"
    "    fragColour.rgb += mix(rr3WSky, vec3(0.92, 0.93, 0.95), 0.45) * (rr3ASpec + rr3AFres * 0.09) * rr3WAsph * (1.0 - 0.5 * rr3WLoose) * uRr3NextParams.z;\n"
    "#endif\n"
    "    if (uRr3NextParams.y > 0.001) {\n"
    "      mediump float rr3AWet = uRr3NextParams.y * uRr3NextParams.y;\n"
    "      // Isotropic world-space organic rain puddles (ZERO UV-stretched stripes on Spa/AC tracks!)\n"
    "      mediump float rr3APdlW = sin(rr3WPos.x * 0.28 + cos(rr3WPos.y * 0.24) * 1.35) * cos(rr3WPos.y * 0.26 - sin(rr3WPos.x * 0.22) * 1.25);\n"
    "      mediump float rr3APdlD = sin(rr3WPos.x * 0.68 - rr3WPos.y * 0.62) * 0.36;\n"
    "      mediump float rr3APuddle = smoothstep(-0.06, 0.38, rr3APdlW + rr3APdlD) * (1.0 - 0.62 * rr3WLoose);\n"
    "      mediump float rr3AFresP = mix(rr3AFres, 0.34 + 0.66 * pow(max(1.0 - rr3ANdotV, 0.0001), 2.0), rr3APuddle);\n"
    "      mediump float rr3AWetSpec = pow(max(rr3WH.y, 0.0001), mix(40.0, 120.0, rr3APuddle)) * (0.35 + 0.85 * rr3APuddle) * uRr3NextParams.y * (1.0 - 0.55 * rr3WLoose);\n"
    "      mediump float rr3ADayScale = clamp(dot(rr3WSky, vec3(0.299, 0.587, 0.114)) * 1.45, 0.08, 1.0);\n"
    "      mediump vec3 rr3APoolSky = mix(rr3WSky * 1.04 + vec3(0.10, 0.12, 0.15) * rr3ADayScale, vec3(0.56, 0.62, 0.70) * rr3ADayScale, clamp(uRr3SurfaceParams.y * 0.75, 0.0, 0.75));\n"
    "      fragColour.rgb *= mix(1.0, mix(0.52, 0.36, rr3APuddle), uRr3NextParams.y * 0.88 * rr3WAsph);\n"
    "      fragColour.rgb = mix(fragColour.rgb, rr3APoolSky, clamp(rr3AFresP * (0.06 + 0.84 * rr3APuddle) * rr3AWet * rr3WAsph * rr3AVis * 0.72, 0.0, 0.64));\n"
    "#ifdef NIGHT\n"
    "      fragColour.rgb += rr3WSky * rr3AWetSpec * rr3AVis * rr3WAsph;\n"
    "#else\n"
    "      fragColour.rgb += mix(rr3WSky, vec3(0.95, 0.96, 0.99), 0.50) * rr3AWetSpec * rr3AVis * rr3WAsph;\n"
    "#endif\n"
    "    }\n"
    "  }\n"
    "  // 2b. Dual-Scale World-Space Organic Grass-Blade & Earthy Soil/Gravel Micro-Detail:\n"
    "  // Breaks up smooth macro-baked grass & sloped embankments (30-55 deg) across all 305 AC\n"
    "  // tracks while strictly excluding vertical walls/fences (<0.35), grey tarmac, vivid\n"
    "  // painted blue/red/yellow barriers/kerbs, and bright white concrete/lines!\n"
    "  mediump float rr3MinRG = min(rr3WBase.r, rr3WBase.g);\n"
    "  mediump float rr3WarmEarth = smoothstep(0.014, 0.055, rr3MinRG - rr3WBase.b);\n"
    "  mediump float rr3PureGreen = smoothstep(0.020, 0.075, rr3WBase.g - max(rr3WBase.r, rr3WBase.b));\n"
    "  mediump float rr3MaxTSat = mix(0.60, 0.82, rr3PureGreen);\n"
    "  mediump float rr3HueNat = max(rr3WarmEarth, rr3PureGreen)\n"
    "      * (1.0 - smoothstep(0.11, 0.21, rr3WBase.r - rr3WBase.g))\n"
    "      * smoothstep(0.045, 0.11, rr3WSat)\n"
    "      * (1.0 - smoothstep(rr3MaxTSat, rr3MaxTSat + 0.16, rr3WSat))\n"
    "      * smoothstep(0.05, 0.13, rr3WLum)\n"
    "      * (1.0 - smoothstep(0.86, 0.96, rr3WLum));\n"
    "  mediump float rr3TerrMask = rr3HueNat * rr3TerrSlope * rr3WOpaque * (1.0 - rr3WAsph);\n"
    "  if (rr3TerrMask > 0.02 && (uRr3NextParams.z > 0.001 || uRr3NextParams.w > 0.001)) {\n"
    "    // hatch.m3g a_Position.xz (vRr3WorldXZ) is ALREADY in world meters (1.0 u/m),\n"
    "    // while clip pos.w (1/gl_FragCoord.w) is in RR3 32 u/m view space!\n"
    "    highp vec2 rr3TPos = vRr3WorldXZ;\n"
    "    highp float rr3ViewM = 0.03125 / max(gl_FragCoord.w, 0.00005);\n"
    "    mediump float rr3TMacroFade = 1.0 - smoothstep(55.0, 175.0, float(rr3ViewM));\n"
    "    mediump float rr3TNear = 1.0 - smoothstep(18.0, 75.0, float(rr3ViewM));\n"
    "    mediump float rr3TMicro = 1.0 - smoothstep(10.0, 38.0, float(rr3ViewM));\n"
    "    mediump float rr3TUltra = 1.0 - smoothstep(7.0, 26.0, float(rr3ViewM));\n"
    "    // Scale 1: Subtle macro turf/soil mottling (~2.2 m, 1-octave to halve Mesa nv50_ir compile bloat)\n"
    "    mediump float rr3TMacro = rr3TerrNoise(rr3TPos * 0.45);\n"
    "    mediump float rr3TMacroC = clamp((rr3TMacro - 0.5) * 2.4, -1.0, 1.0);\n"
    "    // Scale 2..3: Nyquist-bandlimited grass clumps (~14 cm) + razor-crisp ridged\n"
    "    // 1-2 cm grass blades & fine gravel pebbles (48 & 92 cyc/m, 4 total noise taps vs 7)!\n"
    "    mediump float rr3TFine = 0.5;\n"
    "    mediump float rr3TFineC = 0.0;\n"
    "    mediump float rr3TSpike = 0.0;\n"
    "    if (rr3TNear > 0.01) {\n"
    "      highp vec2 rr3TFineP = vec2(rr3TPos.x * 5.20 - rr3TPos.y * 8.40, rr3TPos.x * 8.40 + rr3TPos.y * 5.20);\n"
    "      rr3TFine = rr3TerrNoise(rr3TFineP);\n"
    "      rr3TFineC = clamp((rr3TFine - 0.5) * 2.6, -1.0, 1.0);\n"
    "      if (rr3TUltra > 0.01) {\n"
    "        highp vec2 rr3TSpikeP = vec2(rr3TPos.x * 23.0 - rr3TPos.y * 42.0, rr3TPos.x * 42.0 + rr3TPos.y * 23.0);\n"
    "        highp vec2 rr3TGravelP = vec2(rr3TPos.x * 78.0 + rr3TPos.y * 49.0, -rr3TPos.x * 49.0 + rr3TPos.y * 78.0);\n"
    "        mediump float rr3TN1 = rr3TerrNoise(rr3TSpikeP);\n"
    "        mediump float rr3TN2 = rr3TerrNoise(rr3TGravelP);\n"
    "        mediump float rr3TRidge1 = (1.0 - 2.0 * abs(rr3TN1 - 0.5)) * 2.0 - 1.0;\n"
    "        mediump float rr3TRidge2 = clamp((rr3TN2 - 0.5) * 3.6, -1.0, 1.0);\n"
    "        rr3TSpike = rr3TRidge1 * 0.52 + rr3TRidge2 * 0.48;\n"
    "      }\n"
    "    }\n"
    "    // Strong crisp 1-2 cm blades/pebbles on smooth macro terrain; gentle 0.45x on crisp Brands Hatch grass\n"
    "    mediump float rr3TSmooth = mix(1.18, 0.45, smoothstep(0.12, 0.38, rr3WGrad));\n"
    "    mediump float rr3TMod = clamp(1.0 + (rr3TMacroC * 0.070 * rr3TMacroFade\n"
    "        + rr3TFineC * 0.16 * rr3TNear * (0.55 + 0.45 * rr3TMicro)\n"
    "        + rr3TSpike * 0.35 * rr3TUltra) * rr3TSmooth * rr3TerrMask, 0.54, 1.38);\n"
    "    mediump vec3 rr3THueShift = mix(vec3(1.03, 0.99, 0.93), vec3(0.94, 1.04, 0.94), rr3TMacro);\n"
    "    // Deepen over-lit pale cream/banana-yellow AC grass & runoff highlights (>0.50) into rich natural\n"
    "    // Scandinavian meadow green & warm earthy gravel while leaving Brands Hatch's L=0.50 grass untouched!\n"
    "    mediump float rr3TFragL = dot(fragColour.rgb, vec3(0.299, 0.587, 0.114));\n"
    "    mediump float rr3TPale = smoothstep(0.50, 0.78, rr3TFragL) * rr3TerrMask;\n"
    "    mediump float rr3IsGrs = smoothstep(-0.04, 0.02, rr3WBase.g - rr3WBase.r);\n"
    "    mediump vec3 rr3TameCol = mix(vec3(0.70, 0.71, 0.61), vec3(0.60, 0.73, 0.59), rr3IsGrs);\n"
    "    mediump vec3 rr3TTame = mix(vec3(1.0), rr3TameCol, rr3TPale);\n"
    "    fragColour.rgb *= rr3TMod * mix(vec3(1.0), rr3THueShift, rr3TerrMask * rr3TMacroFade * 0.70) * rr3TTame;\n"
    "  }\n"
    "  // 3. Building & Architecture Details: subtle vertical facade micro-relief, tinted\n"
    "  //    grandstand/tower window Fresnel sky reflections & warm lit Night windows\n"
    "  mediump float rr3IsArch = clamp((1.0 - rr3Horiz) + (1.0 - rr3BelowEye), 0.0, 1.0) * rr3WOpaque * (1.0 - rr3WAsph) * (1.0 - rr3TerrMask * 0.85);\n"
    "  if (rr3IsArch > 0.05) {\n"
    "    // Subtle masonry / concrete panel / facade louver micro-relief (never washes out white walls)\n"
    "    mediump float rr3ArchRelief = clamp(1.0 + (rr3Dx + rr3Dy) * 1.40, 0.90, 1.10);\n"
    "    fragColour.rgb *= mix(1.0, rr3ArchRelief, rr3IsArch * rr3WDistFade * 0.52 * clamp(uRr3NextParams.z, 0.0, 1.0));\n"
    "    // Tinted smooth dark architectural glass windows on grandstands, pit towers & skyscrapers\n"
    "    mediump float rr3ArchWin = smoothstep(0.03, 0.09, rr3WLum) * (1.0 - smoothstep(0.22, 0.34, rr3WLum)) * (1.0 - smoothstep(0.14, 0.28, rr3WSat)) * (1.0 - smoothstep(0.08, 0.22, rr3WGrad)) * rr3IsArch;\n"
    "    if (rr3ArchWin > 0.02 && uRr3NextParams.w > 0.001) {\n"
    "      mediump float rr3WinNdotV = clamp(abs(rr3WV.z), 0.0, 1.0);\n"
    "      mediump float rr3WinFres = 0.14 + 0.86 * pow(max(1.0 - rr3WinNdotV, 0.0001), 3.0);\n"
    "      fragColour.rgb += rr3WSky * rr3WinFres * 0.24 * rr3WVis * rr3ArchWin * rr3WDistFade * uRr3NextParams.w;\n"
    "#ifdef NIGHT\n"
    "      mediump float rr3LitCell = step(0.58, fract(sin(dot(floor(vRr3WorldXZ * 0.16), vec2(12.9898, 78.233))) * 43758.5453));\n"
    "      fragColour.rgb += vec3(1.00, 0.78, 0.44) * 0.24 * rr3LitCell * rr3ArchWin * uRr3NextParams.w;\n"
    "#endif\n"
    "    }\n"
    "  }\n"
    "}\n"
    "if (uRr3NextParams.z > 0.001 || uRr3NextParams.w > 0.001) {\n"
    "  // Highlight shoulder gated inside Next params (zero alteration on Stock/soft decals)\n"
    "  mediump float rr3WPeak = max(fragColour.r, max(fragColour.g, fragColour.b));\n"
    "  if (rr3WPeak > 0.78) {\n"
    "    mediump float rr3WEx = rr3WPeak - 0.78;\n"
    "    mediump float rr3WSoft = 0.78 + 0.18 * (rr3WEx / (rr3WEx + 0.22));\n"
    "    fragColour.rgb *= (rr3WSoft / rr3WPeak);\n"
    "  }\n"
    "}\n"
    "#endif\n";

constexpr const char* kWorldAlphaCutoutAnchor =
    "lowp vec4 fragColour = diffuseTexture;";

constexpr const char* kWorldAlphaCutoutSnippet =
    "\n#if defined(SHADOW_MAP) && !defined(CLOUDS) && !defined(PER_PIXEL_SPEC) && !defined(TRAMTRACKS) && !defined(ADD_FOG) && !defined(ALPHA_MODULATE) && !defined(VERTEX_COLOUR) && !defined(CURRENT_COLOUR)\n"
    "if (fragColour.a < 0.35) { discard; }\n"
    "#endif\n";

constexpr const char* kWorldAlphaCutoutBlendAwareSnippet =
    "\n#if defined(SHADOW_MAP) && !defined(CLOUDS) && !defined(PER_PIXEL_SPEC) && !defined(TRAMTRACKS) && !defined(ADD_FOG) && !defined(ALPHA_MODULATE) && !defined(VERTEX_COLOUR) && !defined(CURRENT_COLOUR)\n"
    "if (uRr3NextParams.x >= -0.5 && fragColour.a < 0.35) { discard; }\n"
    "#endif\n";

// 6. Track Wirefence / Catchfence / Steel Poles PBR (basic_lighting.fsh, 20 variants)
// Restrained satin steel mesh without high-frequency wire shimmering or bright
// aliasing lines overpowering the hero car (strictly excludes #ifdef TREES).
constexpr const char* kFenceMetalSnippet =
    "\n#if !defined(ADD_FOG) && !defined(ALPHA_MODULATE)\n"
    "// Unconditional alpha-cutout discard for foliage/trees/catchfences across all 20 variants:\n"
    "// matches EA stock ALPHA_TEST (0.35) so transparent billboard corners & DXT5 halos never write Z!\n"
    "if (diffuseTexture.a < 0.35) { discard; }\n"
    "// Clean high-shoulder protection above 0.86 preserves crisp sunlit concrete & white signs\n"
    "// without ever squashing bright surfaces into dirty grey mud!\n"
    "{\n"
    "  mediump float rr3BPeak = max(diffuseTexture.r, max(diffuseTexture.g, diffuseTexture.b));\n"
    "  if (rr3BPeak > 0.86) {\n"
    "    mediump float rr3BSoft = 0.86 + (rr3BPeak - 0.86) / (1.0 + (rr3BPeak - 0.86) * 2.2);\n"
    "    diffuseTexture.rgb *= (rr3BSoft / rr3BPeak);\n"
    "  }\n"
    "}\n"
    "#if !defined(TREES)\n"
    "if (uRr3NextParams.w > 0.001) {\n"
    "  mediump vec3 rr3FBase = texture2D(s_Texture0, v_TexCoord0).rgb;\n"
    "  mediump float rr3FLum = dot(rr3FBase, vec3(0.299, 0.587, 0.114));\n"
    "  mediump vec3 rr3FN = normalize(v_VertexNormalModelSpace);\n"
    "  mediump vec3 rr3FV = normalize(vRr3ViewDir);\n"
    "  mediump vec3 rr3FH = normalize(vRr3HalfVec);\n"
    "  mediump float rr3FNdotH = max(0.0, abs(dot(rr3FN, rr3FH)));\n"
    "  mediump float rr3FNdotV = clamp(abs(dot(rr3FN, rr3FV)), 0.0, 1.0);\n"
    "  mediump float rr3FFres = 0.22 + 0.78 * pow(max(1.0 - rr3FNdotV, 0.0001), 2.8);\n"
    "  mediump float rr3FSpec = pow(max(rr3FNdotH, 0.0001), 32.0) * 0.85 + pow(max(rr3FNdotH, 0.0001), 9.0) * 0.28;\n"
    "  mediump vec3 rr3FF0 = vec3(0.84, 0.85, 0.87);\n"
    "  mediump vec3 rr3FLight = clamp(v_DiffuseColour + u_LightAmbientColour, vec3(0.24), vec3(1.35));\n"
    "#ifdef FOG\n"
    "  mediump float rr3FDistFade = clamp(1.0 - v_FogFactor * 1.5, 0.12, 1.0);\n"
    "#else\n"
    "  mediump float rr3FDistFade = 1.0;\n"
    "#endif\n"
    "#ifdef WIREFENCE\n"
    "  mediump float rr3FStr = uRr3NextParams.w * rr3FDistFade;\n"
    "  // Tame stock 1.85x wirefence glare into calm satin galvanized steel strands\n"
    "  diffuseTexture.rgb *= mix(1.0, 0.58 + 0.24 * rr3FLum, rr3FStr * 0.72);\n"
    "  diffuseTexture.rgb += (rr3FF0 * rr3FSpec * 0.42 + vec3(0.72, 0.74, 0.77) * rr3FFres * 0.22) * rr3FLight * rr3FStr;\n"
    "#else\n"
    "  mediump float rr3FMax = max(rr3FBase.r, max(rr3FBase.g, rr3FBase.b));\n"
    "  mediump float rr3FMin = min(rr3FBase.r, min(rr3FBase.g, rr3FBase.b));\n"
    "  mediump float rr3FSat = (rr3FMax - rr3FMin) / (rr3FMax + 0.001);\n"
    "  mediump float rr3FMask = smoothstep(0.08, 0.22, rr3FLum) * (1.0 - smoothstep(0.12, 0.26, rr3FSat));\n"
    "  mediump float rr3FStr = rr3FMask * rr3FDistFade * uRr3NextParams.w;\n"
    "  diffuseTexture.rgb *= mix(1.0, 0.56, rr3FStr * 0.68);\n"
    "  diffuseTexture.rgb += (rr3FF0 * rr3FSpec * 0.52 + vec3(0.74, 0.76, 0.79) * rr3FFres * 0.24) * rr3FLight * rr3FStr;\n"
    "#endif\n"
    "}\n"
    "#endif\n"
    "#endif\n";

// 7a. Paired Vertex Snippet for basic.vsh (93 variants) — only touches
// u_EyePosModelSpace / u_LightDirModelSpace / a_Normal inside #if blocks where
// stock basic.vsh ALREADY declares & uses them (zero new active uniforms/attribs!).
constexpr const char* kBasicVshSnippet =
    "\n#ifdef REQUIRE_Normal\n"
    "  mediump float rr3UpY = clamp(normalize(a_Normal).y, 0.0, 1.0);\n"
    "#else\n"
    "  mediump float rr3UpY = 1.0;\n"
    "#endif\n"
    "  vRr3WorldXZ = a_Position.xz;\n"
    "#if (defined(FOG) && defined(SUN_FOG)) || defined(SPEC_MAP) || defined(PER_PIXEL_SPEC)\n"
    "  highp vec3 rr3V2E = normalize(u_EyePosModelSpace - a_Position);\n"
    "  vRr3ViewDir = vec4(rr3V2E, rr3UpY);\n"
    "  vRr3HalfVec = normalize(u_LightDirModelSpace + rr3V2E);\n"
    "#else\n"
    "  vRr3ViewDir = vec4(0.0, 0.40, 0.916, rr3UpY);\n"
    "  vRr3HalfVec = vec3(0.32, 0.72, 0.615);\n"
    "#endif\n";

// 7b. Paired Vertex Snippet for basic_lighting.vsh (20 variants) — same zero-new-uniform rule!
constexpr const char* kBasicLightingVshSnippet =
    "\n#if defined(FOG) && defined(SUN_FOG)\n"
    "  highp vec3 rr3V2E = normalize(u_EyePosModelSpace - a_Position);\n"
    "  vRr3ViewDir = rr3V2E;\n"
    "  vRr3HalfVec = normalize(u_LightDirModelSpace + rr3V2E);\n"
    "#else\n"
    "  vRr3ViewDir = vec3(0.0, 0.38, 0.925);\n"
    "  vRr3HalfVec = normalize(u_LightDirModelSpace + vec3(0.0, 0.38, 0.925));\n"
    "#endif\n";

bool insertAfterFirst(std::string& text, const char* anchor,
                      const char* snippet) {
    const size_t pos = text.find(anchor);
    if (pos == std::string::npos) {
        return false;
    }
    text.insert(pos + std::strlen(anchor), snippet);
    return true;
}

bool insertBeforeFirst(std::string& text, const char* anchor,
                       const char* snippet) {
    const size_t pos = text.find(anchor);
    if (pos == std::string::npos) {
        return false;
    }
    text.insert(pos, snippet);
    return true;
}

bool insertBeforeMain(std::string& text, const char* decl) {
    const size_t mainPos = text.find("void main()");
    if (mainPos == std::string::npos) {
        return false;
    }
    // Reject multi-main shaders (e.g. #ifdef-switched full_screen_effects.fsh)
    if (text.find("void main()", mainPos + 11u) != std::string::npos) {
        return false;
    }
    text.insert(mainPos, decl);
    return true;
}

bool replaceFirst(std::string& text, const char* anchor,
                  const char* replacement) {
    const size_t pos = text.find(anchor);
    if (pos == std::string::npos) {
        return false;
    }
    text.replace(pos, std::strlen(anchor), replacement);
    return true;
}

void injectCarNegativeLodBias(std::string& text) {
    const size_t pos = text.find(kStockBiasMacro);
    if (pos != std::string::npos) {
        text.replace(pos, std::strlen(kStockBiasMacro), kCarBiasMacro);
    }
}

void injectRoadNegativeLodBias(std::string& text) {
    const size_t pos = text.find(kStockBiasMacro);
    if (pos != std::string::npos) {
        text.replace(pos, std::strlen(kStockBiasMacro), kRoadBiasMacro);
    }
}

void injectWorldNegativeLodBias(std::string& text) {
    if (text.find("#define CLOUDS") != std::string::npos) {
        return;
    }
    const size_t pos = text.find(kStockBiasMacro);
    if (pos != std::string::npos) {
        text.replace(pos, std::strlen(kStockBiasMacro), kWorldBiasMacro);
    }
}

}  // namespace

ShaderFamily classifyGuestShader(const std::string& original) {
    if (original.empty()) {
        return ShaderFamily::None;
    }
    if (original.find("gl_Position") != std::string::npos &&
        original.find("gl_FragColor") == std::string::npos) {
        if (original.find("//  basic.vsh") != std::string::npos ||
            original.find("//  basicv.xsh") != std::string::npos ||
            original.find("//  basic_lighting.vsh") != std::string::npos ||
            original.find("//  flat_colour.vsh") != std::string::npos ||
            original.find("//  car.vsh") != std::string::npos ||
            original.find("//  carv.xsh") != std::string::npos ||
            original.find("//  car_interior.vsh") != std::string::npos) {
            return ShaderFamily::VertexHelper;
        }
        return ShaderFamily::None;
    }
    if (original.find("//  car_interior.fsh") != std::string::npos) {
        return ShaderFamily::CarInterior;
    }
    if (original.find("//  mirror.fsh") != std::string::npos) {
        return ShaderFamily::CarMirror;
    }
    if (original.find("//  depth_of_field.fsh") != std::string::npos) {
        return ShaderFamily::PhotoDof;
    }
    if (original.find("//  car.fsh") != std::string::npos ||
        original.find("//  carf.xsh") != std::string::npos ||
        original.find("//  flat_colour.fsh") != std::string::npos ||
        original.find("//  shadow.fsh") != std::string::npos ||
        original.find(kCarPaintAnchor) != std::string::npos) {
        return ShaderFamily::CarPaint;
    }
    if (original.find("u_EyePosModelSpace") != std::string::npos &&
        original.find("getColourFromLightmap(lightMap)") != std::string::npos) {
        return ShaderFamily::TrackRoad;
    }
    if (original.find("s_trackReflectionSphere") != std::string::npos) {
        return ShaderFamily::TrackMirror;
    }
    if (original.find("//  basic_lighting.fsh") != std::string::npos) {
        return ShaderFamily::TrackFence;
    }
    if (original.find("//  basic.fsh") != std::string::npos ||
        original.find("basicf.xsh") != std::string::npos ||
        original.find("basic_low.fsh") != std::string::npos ||
        original.find("mu_DetailIntensity") != std::string::npos) {
        return ShaderFamily::TrackWorld;
    }
    return ShaderFamily::None;
}

PatchResult patchGuestShader(const std::string& original,
                             std::string& outPatched) {
    PatchResult res{};
    if (original.empty()) {
        return res;
    }

    // --- Vertex Shader Path (paired with basic.fsh & basic_lighting.fsh) ---
    if (original.find("gl_Position") != std::string::npos &&
        original.find("gl_FragColor") == std::string::npos) {
        if (original.find("vRr3ViewDir") != std::string::npos) {
            return res;
        }
        // A. basic.vsh / basicv.xsh (93 variants)
        if ((original.find("//  basic.vsh") != std::string::npos ||
             original.find("//  basicv.xsh") != std::string::npos) &&
            original.find(kVertexPosAnchor) != std::string::npos) {
            std::string work = original;
            if (!insertBeforeMain(work, kBasicWorldVaryingDecl)) {
                return res;
            }
            if (insertBeforeFirst(work, kVertexPosAnchor, kBasicVshSnippet)) {
                outPatched = std::move(work);
                res.family = ShaderFamily::VertexHelper;
                res.patched = true;
                res.injections = 1;
            }
            return res;
        }
        // B. basic_lighting.vsh (20 variants — WIREFENCE & trackside poles)
        if (original.find("//  basic_lighting.vsh") != std::string::npos &&
            original.find(kVertexPosAnchor) != std::string::npos) {
            std::string work = original;
            if (!insertBeforeMain(work, kWorldVaryingDecl)) {
                return res;
            }
            if (insertBeforeFirst(work, kVertexPosAnchor,
                                  kBasicLightingVshSnippet)) {
                outPatched = std::move(work);
                res.family = ShaderFamily::VertexHelper;
                res.patched = true;
                res.injections = 1;
            }
            return res;
        }
        // C. flat_colour.vsh (6 variants — dark painted aero wings / chassis)
        if (original.find("//  flat_colour.vsh") != std::string::npos &&
            original.find(kFlatVertexPosAnchor) != std::string::npos &&
            original.find("v_Rr3FlatPos") == std::string::npos) {
            std::string work = original;
            if (!insertBeforeMain(work, kFlatVaryingDecl)) {
                return res;
            }
            if (insertBeforeFirst(work, kFlatVertexPosAnchor,
                                  kFlatVshSnippet)) {
                outPatched = std::move(work);
                res.family = ShaderFamily::VertexHelper;
                res.patched = true;
                res.injections = 1;
            }
            return res;
        }
        // D. car.vsh (330 variants — pass unnormalized model-space view vector for
        //    true per-pixel curved cubemap reflection & Fresnel in car.fsh)
        if (original.find("//  car.vsh") != std::string::npos &&
            original.find(kCarVshEyeAnchor) != std::string::npos &&
            original.find("vRr3ViewModel") == std::string::npos) {
            std::string work = original;
            if (!insertBeforeMain(work, kCarVshVaryingDecl)) {
                return res;
            }
            if (insertAfterFirst(work, kCarVshEyeAnchor, kCarVshViewSnippet)) {
                outPatched = std::move(work);
                res.family = ShaderFamily::VertexHelper;
                res.patched = true;
                res.injections = 1;
            }
            return res;
        }
        return res;
    }

    // --- Fragment Shader Path ---
    if (original.find("gl_FragColor") == std::string::npos ||
        original.find(kUniformName) != std::string::npos ||
        original.find(kDofReversedZUniformName) != std::string::npos) {
        return res;
    }

    // 1. Car paint / exterior / chase-cam cab / glass shader family (car.fsh, 330 variants)
    if (original.find(kCarPaintAnchor) != std::string::npos &&
        original.find(kCarDiffuseAnchor) != std::string::npos) {
        std::string work = original;
        const bool hasPerPixelCube =
            original.find(kCarCubeReadAnchor) != std::string::npos &&
            original.find(kCarFresnelReadAnchor) != std::string::npos;
        if (!insertBeforeMain(work, hasPerPixelCube ? kCarFshUniformAndVaryingDecl
                                                    : kUniformDecl)) {
            return res;
        }
        injectCarNegativeLodBias(work);
        if (hasPerPixelCube) {
            replaceFirst(work, kCarCubeReadAnchor, kCarPerPixelCubeReplacement);
            replaceFirst(work, kCarFresnelReadAnchor,
                         kCarPerPixelFresnelReplacement);
            replaceFirst(work, kCarGroundReflGlassAnchor,
                         kCarGroundReflGlassReplacement);
            replaceFirst(work, kCarGroundReflPaintAnchor,
                         kCarGroundReflPaintReplacement);
        }
        replaceFirst(work, kCarSoftShadowAnchor, kCarSoftShadowReplacement);
        int inj = 0;
        if (insertAfterFirst(work, kCarDiffuseAnchor, kCarGiAndMetalSnippet)) ++inj;
        if (insertAfterFirst(work, kCarPaintAnchor, kCarClearcoatSnippet)) ++inj;
        if (insertAfterFirst(work, kCarSpecMaskAlphaAnchor, kCarSpecMaskAeroSnippet)) ++inj;
        if (insertAfterFirst(work, kCarGlassAnchor, kCarGlassSnippet)) ++inj;
        if (insertAfterFirst(work, kCarRotorAnchor, kCarRotorSnippet)) ++inj;
        if (inj >= 2) {
            outPatched = std::move(work);
            res.family = ShaderFamily::CarPaint;
            res.patched = true;
            res.injections = inj;
        }
        return res;
    }

    // 2. Car Interior / Cockpit & Rollcage shader family (car_interior.fsh, 3 variants)
    if (original.find("//  car_interior.fsh") != std::string::npos &&
        original.find(kCarInteriorSpecAnchor) != std::string::npos) {
        std::string work = original;
        if (!insertBeforeMain(work, kUniformDecl)) {
            return res;
        }
        injectCarNegativeLodBias(work);
        replaceFirst(work, kCarInteriorCubeAnchor, kCarInteriorCubeReplacement);
        replaceFirst(work, kCarInteriorShadow1Anchor,
                     kCarInteriorShadow1Replacement);
        replaceFirst(work, kCarInteriorShadow2Anchor,
                     kCarInteriorShadow2Replacement);
        replaceFirst(work, kCarSoftShadowAnchor, kCarSoftShadowReplacement);
        const size_t litStart = work.find(kCarInteriorLightingStartAnchor);
        const size_t litEnd = (litStart != std::string::npos)
                                  ? work.find(kCarInteriorLightingEndAnchor, litStart)
                                  : std::string::npos;
        if (litStart != std::string::npos && litEnd != std::string::npos) {
            work.replace(litStart, litEnd - litStart, kCarInteriorMetalSnippet);
            outPatched = std::move(work);
            res.family = ShaderFamily::CarInterior;
            res.patched = true;
            res.injections = 1;
        } else if (insertAfterFirst(work, kCarInteriorSpecAnchor,
                                    kCarInteriorMetalSnippet)) {
            outPatched = std::move(work);
            res.family = ShaderFamily::CarInterior;
            res.patched = true;
            res.injections = 1;
        }
        return res;
    }

    // 3. Track road / normal-mapped asphalt shader family (ground_normf.xsh, 9 variants)
    // Restores crisp negative LOD bias (-0.42) & full tactile asphalt detail grit so
    // the track surface stays sharp and punchy without softening or blue haze.
    if (original.find("u_EyePosModelSpace") != std::string::npos &&
        original.find("getColourFromLightmap(lightMap)") != std::string::npos &&
        original.find("v_DetailMapCoord") != std::string::npos) {
        std::string work = original;
        if (!insertBeforeMain(work, kRoadUniformDecl)) {
            return res;
        }
        injectRoadNegativeLodBias(work);
        replaceFirst(work, kRoadDetailGritAnchor, kRoadDetailGritCalm);
        replaceFirst(work, kRoadSpecGritAnchor, kRoadSpecGritCalm);
        const size_t specPos = work.find(kRoadSpecAnchor);
        if (specPos != std::string::npos) {
            const size_t endifPos = work.find("#endif", specPos);
            if (endifPos != std::string::npos) {
                work.insert(endifPos + 6u, kRoadNextSnippet);
                outPatched = std::move(work);
                res.family = ShaderFamily::TrackRoad;
                res.patched = true;
                res.injections = 1;
            }
        }
        return res;
    }

    // 4. Trackside reflective glass / hemisphere shader family (6 variants)
    if (original.find("s_trackReflectionSphere") != std::string::npos &&
        original.find(kMirrorHemiAnchor) != std::string::npos) {
        std::string work = original;
        if (!insertBeforeMain(work, kUniformDecl)) {
            return res;
        }
        if (insertAfterFirst(work, kMirrorHemiAnchor, kMirrorHemiSnippet)) {
            outPatched = std::move(work);
            res.family = ShaderFamily::TrackMirror;
            res.patched = true;
            res.injections = 1;
        }
        return res;
    }

    // 5. Track world / guardrails / grandstands / walls shader family (basic.fsh, 93 variants)
    // Keeps stock mip LOD bias and calms detail grit so grandstands & barriers
    // support the car rather than competing with it visually.
    if (original.find("mu_DetailIntensity") != std::string::npos &&
        original.find("u_EyePosModelSpace") == std::string::npos &&
        original.find(kWorldLightmapAnchor) != std::string::npos &&
        original.find("diffuseTexture") != std::string::npos) {
        std::string work = original;
        std::string decl = std::string(kRoadUniformDecl) + kBasicWorldVaryingDecl + kBasicWorldNoiseHelper;
        if (!insertBeforeMain(work, decl.c_str())) {
            return res;
        }
        injectWorldNegativeLodBias(work);
        replaceFirst(work, kWorldDetailShadowAnchor, kWorldDetailShadowCalm);
        replaceFirst(work, kWorldDetailPlainAnchor, kWorldDetailPlainCalm);
        int inj = 0;
        insertAfterFirst(work, kWorldAlphaCutoutAnchor,
                         kWorldAlphaCutoutBlendAwareSnippet);
        if (insertAfterFirst(work, kWorldLightmapAnchor, kWorldGiSnippet)) ++inj;
        // Inject metallic guardrail PBR right before the main() #ifdef FOG block
        const size_t mainPos = work.find("void main()");
        if (mainPos != std::string::npos) {
            const size_t fogPos = work.find(kWorldFogAnchor, mainPos);
            if (fogPos != std::string::npos) {
                work.insert(fogPos, kWorldMetalSnippet);
                ++inj;
            }
        }
        if (inj >= 2) {
            outPatched = std::move(work);
            res.family = ShaderFamily::TrackWorld;
            res.patched = true;
            res.injections = inj;
        }
        return res;
    }

    // 6. Track wirefences, catchfences & metal poles shader family (basic_lighting.fsh, 20 variants)
    // Keeps stock mip LOD bias so fine wire mesh stays calm without aliasing shimmer.
    if (original.find("//  basic_lighting.fsh") != std::string::npos &&
        original.find(kFenceDiffuseAnchor) != std::string::npos) {
        std::string work = original;
        std::string decl = std::string(kUniformDecl) + kWorldVaryingDecl;
        if (!insertBeforeMain(work, decl.c_str())) {
            return res;
        }
        const size_t wfPos = work.find(kFenceWireEndAnchor);
        if (wfPos != std::string::npos) {
            const size_t endifPos = work.find("#endif", wfPos);
            if (endifPos != std::string::npos) {
                work.insert(endifPos + 6u, kFenceMetalSnippet);
                outPatched = std::move(work);
                res.family = ShaderFamily::TrackFence;
                res.patched = true;
                res.injections = 1;
            }
        }
        return res;
    }

    // 6b. Fallback alpha-cutout for any basic_low.fsh / unpatched basic.fsh variant
    if ((original.find("basic_low.fsh") != std::string::npos ||
         original.find("//  basic.fsh") != std::string::npos ||
         original.find("basicf.xsh") != std::string::npos) &&
        original.find("s_Texture0") != std::string::npos) {
        std::string work = original;
        if (insertAfterFirst(work, kWorldAlphaCutoutAnchor, kWorldAlphaCutoutSnippet)) {
            outPatched = std::move(work);
            res.family = ShaderFamily::TrackWorld;
            res.patched = true;
            res.injections = 1;
            return res;
        }
        const char* altAnchor = "gl_FragColor = ";
        const size_t gp = work.find(altAnchor);
        if (gp != std::string::npos && work.find("diffuseTexture") != std::string::npos) {
            work.insert(gp,
                        "#if defined(SHADOW_MAP) && !defined(CLOUDS) && !defined(PER_PIXEL_SPEC) && !defined(TRAMTRACKS) && !defined(ADD_FOG) && !defined(ALPHA_MODULATE) && !defined(VERTEX_COLOUR) && !defined(CURRENT_COLOUR)\n"
                        "if (diffuseTexture.a < 0.35) { discard; }\n"
                        "#endif\n\t");
            outPatched = std::move(work);
            res.family = ShaderFamily::TrackWorld;
            res.patched = true;
            res.injections = 1;
            return res;
        }
    }

    // 7. Flat-colour dark painted aero wings / splitters / chassis (flat_colour.fsh, 4 variants)
    if (original.find("//  flat_colour.fsh") != std::string::npos &&
        original.find(kFlatFragOutAnchor) != std::string::npos) {
        std::string work = original;
        std::string decl = std::string(kUniformDecl) + kFlatVaryingDecl;
        if (!insertBeforeMain(work, decl.c_str())) {
            return res;
        }
        if (insertBeforeFirst(work, kFlatFragOutAnchor, kFlatAeroSnippet)) {
            outPatched = std::move(work);
            res.family = ShaderFamily::CarPaint;
            res.patched = true;
            res.injections = 1;
        }
        return res;
    }

    // 7b. Soft-penumbra ground car cast shadow (shadow.fsh, 2 variants)
    if (original.find("//  shadow.fsh") != std::string::npos &&
        original.find(kGroundShadow1Anchor) != std::string::npos) {
        std::string work = original;
        if (!insertBeforeMain(work, kUniformDecl)) {
            return res;
        }
        int inj = 0;
        if (replaceFirst(work, kGroundShadow1Anchor, kGroundShadow1Replacement)) ++inj;
        if (replaceFirst(work, kGroundShadow2Anchor, kGroundShadow2Replacement)) ++inj;
        if (replaceFirst(work, kCarSoftShadowAnchor, kCarSoftShadowReplacement)) ++inj;
        if (inj >= 2) {
            outPatched = std::move(work);
            res.family = ShaderFamily::CarPaint;
            res.patched = true;
            res.injections = inj;
        }
        return res;
    }

    // 8. Photo Mode Depth of Field (depth_of_field.fsh, 4 passes)
    // Keep PASS_4_COMPOSIT and all stock varying declarations untouched so
    // Maxwell VS/FS varying signatures (0x0a / 0xaaa) stay bit-exact.
    if (original.find("//  depth_of_field.fsh") != std::string::npos &&
        original.find("calculate_CoC") != std::string::npos) {
        std::string work = original;
        int inj = 0;

        auto replaceSpan = [](std::string& s, const char* startAnchor,
                              const char* endAnchor,
                              const char* replacement) -> bool {
            const size_t startPos = s.find(startAnchor);
            if (startPos == std::string::npos) return false;
            const size_t endPos = s.find(endAnchor, startPos);
            if (endPos == std::string::npos) return false;
            s.replace(startPos, endPos - startPos, replacement);
            return true;
        };

        if (replaceSpan(work, "lowp float calculate_CoC( highp float depth )",
                        "#endif // PASS_1_WRITE_COC", kDofPass1Replacement)) {
            ++inj;
        }
        if (replaceSpan(work, "varying lowp vec2 v_TexCoord1;",
                        "#endif // PASS_2_VERTICAL_BLUR || PASS_3_HORIZONTAL_BLUR",
                        kDofBlurReplacement)) {
            ++inj;
        }
        if (inj == 2) {
            outPatched = std::move(work);
            res.family = ShaderFamily::PhotoDof;
            res.patched = true;
            res.injections = inj;
        }
        return res;
    }

    // 9. Cockpit & side rearview mirror reflection shader (mirror.fsh)
    // Safeguards against zero/uninitialized u_MirrorTint on direct-launch tracks,
    // preserves crisp real-time cubemap reflection clarity, and cools sunny-blue
    // mirror sky reflections into overcast slate during Rain/Thunderstorm!
    if (original.find("//  mirror.fsh") != std::string::npos &&
        original.find("cubeHighRes *= u_MirrorTint;") != std::string::npos) {
        std::string work = original;
        if (insertBeforeMain(work, kUniformDecl) &&
            replaceFirst(
                work, "cubeHighRes *= u_MirrorTint;",
                "lowp vec3 rr3MirTint = (u_MirrorTint.r + u_MirrorTint.g + u_MirrorTint.b < 0.05) ? vec3(0.92, 0.95, 0.98) : u_MirrorTint;\n"
                "\tcubeHighRes *= rr3MirTint;\n"
                "\tif (uRr3NextParams.y > 0.55) {\n"
                "\t  mediump float rr3MirLum = dot(cubeHighRes, vec3(0.299, 0.587, 0.114));\n"
                "\t  mediump float rr3MirSkyBlue = smoothstep(0.08, 0.30, cubeHighRes.b - cubeHighRes.r) * smoothstep(0.32, 0.68, cubeHighRes.b);\n"
                "\t  mediump float rr3MirOvercast = clamp((uRr3NextParams.y - 0.50) * 1.45, 0.0, 0.72) * rr3MirSkyBlue;\n"
                "\t  cubeHighRes = mix(cubeHighRes, vec3(rr3MirLum) * vec3(0.76, 0.82, 0.90), rr3MirOvercast);\n"
                "\t}")) {
            outPatched = std::move(work);
            res.family = ShaderFamily::CarMirror;
            res.patched = true;
            res.injections = 1;
        }
        return res;
    }

    return res;
}

void syncLiveParamsFromSettings(const platform::SwitchSettings& settings) {
    const uint64_t cc = floatToMilli(platform::clearcoatStrength(settings.clearcoatLevel));
    const uint64_t wet = floatToMilli(platform::trackWetnessStrength(settings.trackSurface));
    const uint64_t gi = floatToMilli(platform::fakeGiStrength(settings.fakeGiLevel));
    const uint64_t metal = floatToMilli(platform::metalPbrStrength(settings.metalPbrLevel));

    uint64_t prev = g_packedLive.load(std::memory_order_acquire);
    for (;;) {
        const uint64_t prevCc = prev & 0xFFFu;
        const uint64_t prevWet = (prev >> 12) & 0xFFFu;
        const uint64_t prevGi = (prev >> 24) & 0xFFFu;
        const uint64_t prevMetal = (prev >> 36) & 0xFFFu;
        if (prevCc == cc && prevWet == wet && prevGi == gi &&
            prevMetal == metal) {
            return;
        }
        uint64_t gen = ((prev >> 48) + 1u) & 0xFFFFu;
        if (gen == 0u) gen = 1u;
        const uint64_t next = packLive(cc, wet, gi, metal, gen);
        if (g_packedLive.compare_exchange_weak(prev, next,
                                               std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
            return;
        }
    }
}

LiveParams getLiveParams() {
    const uint64_t packed = g_packedLive.load(std::memory_order_acquire);
    LiveParams out{};
    out.clearcoat = static_cast<float>(packed & 0xFFFu) * 0.001f;
    out.wetness = static_cast<float>((packed >> 12) & 0xFFFu) * 0.001f;
    out.fakeGi = static_cast<float>((packed >> 24) & 0xFFFu) * 0.001f;
    out.metalPbr = static_cast<float>((packed >> 36) & 0xFFFu) * 0.001f;
    out.generation = static_cast<uint32_t>((packed >> 48) & 0xFFFFu);
    return out;
}

void setLiveSurfaceType(int surfaceType) {
    if (surfaceType < 0) surfaceType = 0;
    if (surfaceType > 5) surfaceType = 5;
    g_liveSurfaceType.store(surfaceType, std::memory_order_relaxed);
}

int getLiveSurfaceType() {
    return g_liveSurfaceType.load(std::memory_order_relaxed);
}

const char* shaderFamilyName(ShaderFamily fam) {
    switch (fam) {
        case ShaderFamily::CarPaint: return "car";
        case ShaderFamily::TrackRoad: return "road";
        case ShaderFamily::TrackMirror: return "mirror";
        case ShaderFamily::TrackWorld: return "world";
        case ShaderFamily::CarInterior: return "interior";
        case ShaderFamily::TrackFence: return "fence";
        case ShaderFamily::VertexHelper: return "vtx";
        case ShaderFamily::PhotoDof: return "dof";
        case ShaderFamily::CarMirror: return "carmirror";
        case ShaderFamily::None:
        default: return "none";
    }
}

}  // namespace next_shaders
}  // namespace rr3
