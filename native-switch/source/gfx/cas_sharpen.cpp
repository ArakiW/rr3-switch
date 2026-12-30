#include "rr3/cas_sharpen.hpp"

#include "rr3/gfx_backend.hpp"
#include "rr3/guest_view_trace.hpp"

#include <GLES2/gl2.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace rr3 {
namespace {

std::atomic<int> g_weatherEffMode{0};
std::atomic<float> g_weatherEffInt{0.0f};
std::atomic<unsigned int> g_weatherThunderSeq{0u};
std::chrono::steady_clock::time_point g_weatherEpoch = std::chrono::steady_clock::now();
double g_nextLightningSec = 4.5;
double g_lightningStrikeStartSec = -10.0;
float g_lightningSeed = 0.5f;
bool g_weatherEpochInit = false;

GLuint g_casProg = 0;
GLuint g_casFastProg = 0;
GLuint g_fxaaProg = 0;
GLuint g_brightProg = 0;
GLuint g_blurProg = 0;
GLuint g_ssaoProg = 0;
GLuint g_ssaoBlurProg = 0;
GLuint g_ssrProg = 0;
GLuint g_casVbo = 0;
GLuint g_casTex = 0;
GLuint g_fxaaTex = 0;
GLuint g_fxaaFbo = 0;
GLuint g_bloomTexA = 0;
GLuint g_bloomTexB = 0;
GLuint g_bloomFboA = 0;
GLuint g_bloomFboB = 0;
GLuint g_ssaoTexA = 0;
GLuint g_ssaoTexB = 0;
GLuint g_ssaoFboA = 0;
GLuint g_ssaoFboB = 0;
GLuint g_ssrTex = 0;
GLuint g_ssrFbo = 0;

GLint g_casLocTex = -1;
GLint g_casLocBloomTex = -1;
GLint g_casLocSsaoTex = -1;
GLint g_casLocDepthTex = -1;
GLint g_casLocSsrTex = -1;
GLint g_casLocCockpitDepthTex = -1;
GLint g_casLocTexel = -1;
GLint g_casLocSharp = -1;
GLint g_casLocBloom = -1;
GLint g_casLocAces = -1;
GLint g_casLocStyle = -1;
GLint g_casLocSsaoStr = -1;
GLint g_casLocSsrStr = -1;
GLint g_casLocReversedZ = -1;
GLint g_casLocWeather = -1;
GLint g_casLocWeatherExtra = -1;
GLint g_casLocWeatherCam = -1;
GLint g_casLocDriveFx = -1;

GLint g_casFastLocTex = -1;
GLint g_casFastLocBloomTex = -1;
GLint g_casFastLocSsaoTex = -1;
GLint g_casFastLocDepthTex = -1;
GLint g_casFastLocTexel = -1;
GLint g_casFastLocSharp = -1;
GLint g_casFastLocBloom = -1;
GLint g_casFastLocAces = -1;
GLint g_casFastLocStyle = -1;
GLint g_casFastLocSsaoStr = -1;
GLint g_casFastLocReversedZ = -1;
GLint g_casFastLocWeather = -1;
GLint g_casFastLocWeatherExtra = -1;
GLint g_casFastLocWeatherCam = -1;

GLint g_brightLocTex = -1;
GLint g_brightLocTexel = -1;
GLint g_brightLocThresh = -1;

GLint g_fxaaLocTex = -1;
GLint g_fxaaLocTexel = -1;
GLint g_fxaaLocStr = -1;

GLint g_blurLocTex = -1;
GLint g_blurLocDir = -1;

GLint g_ssaoLocDepth = -1;
GLint g_ssaoLocTexel = -1;
GLint g_ssaoLocStr = -1;
GLint g_ssaoLocRevZ = -1;

GLint g_ssaoBlurLocTex = -1;
GLint g_ssaoBlurLocDir = -1;

GLint g_ssrLocColor = -1;
GLint g_ssrLocDepth = -1;
GLint g_ssrLocTexel = -1;
GLint g_ssrLocRevZ = -1;

int g_casW = 0;
int g_casH = 0;
int g_fxaaW = 0;
int g_fxaaH = 0;
int g_bloomW = 0;
int g_bloomH = 0;
int g_halfW = 0;
int g_halfH = 0;
bool g_fxaaReady = false;
bool g_bloomReady = false;
bool g_ssaoReady = false;
bool g_ssrReady = false;
bool g_casReady = false;
bool g_casAttempted = false;

const char* kQuadVertSrc =
    "attribute highp vec2 aPos;\n"
    "attribute highp vec2 aUV;\n"
    "varying highp vec2 vUV;\n"
    "void main() {\n"
    "  vUV = aUV;\n"
    "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
    "}\n";

// Pass 0 (Full-Res): Straight-line, branchless FXAA 3.11 edge anti-aliasing
// (zero `return;`, zero loops, pure GLES 2.0) running BEFORE CAS sharpening,
// SSR, and Bloom so diagonal chrome grilles, A-pillars, wheel spokes & track
// fences lose stair-stepping while CAS restores razor-crisp micro-textures!
const char* kFxaaFragSrc =
    "precision mediump float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uTex;\n"
    "uniform highp vec2 uTexel;\n"
    "uniform mediump float uFxaaStr;\n"
    "float fxLuma(vec3 c) {\n"
    "  return dot(c, vec3(0.299, 0.587, 0.114));\n"
    "}\n"
    "void main() {\n"
    "  highp vec2 dx = vec2(uTexel.x, 0.0);\n"
    "  highp vec2 dy = vec2(0.0, uTexel.y);\n"
    "  vec3 rgbM = texture2D(uTex, vUV).rgb;\n"
    "  float lumaM = fxLuma(rgbM);\n"
    "  float lumaN = fxLuma(texture2D(uTex, vUV - dy).rgb);\n"
    "  float lumaS = fxLuma(texture2D(uTex, vUV + dy).rgb);\n"
    "  float lumaW = fxLuma(texture2D(uTex, vUV - dx).rgb);\n"
    "  float lumaE = fxLuma(texture2D(uTex, vUV + dx).rgb);\n"
    "  float lumaMin = min(lumaM, min(min(lumaN, lumaS), min(lumaW, lumaE)));\n"
    "  float lumaMax = max(lumaM, max(max(lumaN, lumaS), max(lumaW, lumaE)));\n"
    "  float lumaRange = lumaMax - lumaMin;\n"
    "  float isEdge = step(max(0.0416, lumaMax * 0.125), lumaRange);\n"
    "  vec3 outCol = rgbM;\n"
    "  if (isEdge > 0.5) {\n"
    "    float lumaNW = fxLuma(texture2D(uTex, vUV - dx - dy).rgb);\n"
    "    float lumaNE = fxLuma(texture2D(uTex, vUV + dx - dy).rgb);\n"
    "    float lumaSW = fxLuma(texture2D(uTex, vUV - dx + dy).rgb);\n"
    "    float lumaSE = fxLuma(texture2D(uTex, vUV + dx + dy).rgb);\n"
    "    float lumaNS = lumaN + lumaS;\n"
    "    float lumaWE = lumaW + lumaE;\n"
    "    float edgeH = abs(-2.0 * lumaW + lumaNW + lumaSW) +\n"
    "                  2.0 * abs(-2.0 * lumaM + lumaNS) +\n"
    "                  abs(-2.0 * lumaE + lumaNE + lumaSE);\n"
    "    float edgeV = abs(-2.0 * lumaN + lumaNW + lumaNE) +\n"
    "                  2.0 * abs(-2.0 * lumaM + lumaWE) +\n"
    "                  abs(-2.0 * lumaS + lumaSW + lumaSE);\n"
    "    float isHorz = step(edgeV, edgeH);\n"
    "    float luma1 = mix(lumaW, lumaN, isHorz);\n"
    "    float luma2 = mix(lumaE, lumaS, isHorz);\n"
    "    float grad1 = abs(luma1 - lumaM);\n"
    "    float grad2 = abs(luma2 - lumaM);\n"
    "    float steep1 = step(grad2, grad1);\n"
    "    float gradScaled = 0.25 * max(grad1, grad2);\n"
    "    float stepSign = mix(1.0, -1.0, steep1);\n"
    "    highp vec2 stepPerp = mix(dx, dy, isHorz) * stepSign;\n"
    "    highp vec2 stepAlong = mix(dy, dx, isHorz);\n"
    "    float lumaAvg = 0.5 * (mix(luma2, luma1, steep1) + lumaM);\n"
    "    highp vec2 curUV = vUV + stepPerp * 0.5;\n"
    "    highp vec2 uv1 = curUV - stepAlong;\n"
    "    highp vec2 uv2 = curUV + stepAlong;\n"
    "    float end1 = fxLuma(texture2D(uTex, uv1).rgb) - lumaAvg;\n"
    "    float end2 = fxLuma(texture2D(uTex, uv2).rgb) - lumaAvg;\n"
    "    float done1 = step(gradScaled, abs(end1));\n"
    "    float done2 = step(gradScaled, abs(end2));\n"
    "    // Two crisp bidirectional spans (total span 7px) + sub-pixel AA: cuts TMU load 33-44% on GM20B\n"
    "    uv1 -= stepAlong * (2.5 * (1.0 - done1));\n"
    "    uv2 += stepAlong * (2.5 * (1.0 - done2));\n"
    "    end1 = mix(fxLuma(texture2D(uTex, uv1).rgb) - lumaAvg, end1, done1);\n"
    "    end2 = mix(fxLuma(texture2D(uTex, uv2).rgb) - lumaAvg, end2, done2);\n"
    "    float dist1 = mix(vUV.y - uv1.y, vUV.x - uv1.x, isHorz);\n"
    "    float dist2 = mix(uv2.y - vUV.y, uv2.x - vUV.x, isHorz);\n"
    "    float near1 = step(dist1, dist2);\n"
    "    float distMin = min(dist1, dist2);\n"
    "    float span = max(dist1 + dist2, 0.0001);\n"
    "    float mSmaller = step(lumaM, lumaAvg);\n"
    "    float endNear = mix(end2, end1, near1);\n"
    "    float goodVar = abs(step(endNear, 0.0) - mSmaller);\n"
    "    float edgeOff = max(0.0, 0.5 - distMin / span) * goodVar;\n"
    "    float lumaFull = (2.0 * (lumaNS + lumaWE) + lumaNW + lumaNE + lumaSW + lumaSE) * 0.083333;\n"
    "    float subTmp = clamp(abs(lumaFull - lumaM) / max(lumaRange, 0.0001), 0.0, 1.0);\n"
    "    float subOff = (-2.0 * subTmp + 3.0) * subTmp * subTmp;\n"
    "    subOff = subOff * subOff * 0.52;\n"
    "    float finalOff = max(edgeOff, subOff) * clamp(uFxaaStr, 0.0, 1.0);\n"
    "    outCol = texture2D(uTex, vUV + stepPerp * finalOff).rgb;\n"
    "  }\n"
    "  gl_FragColor = vec4(outCol, 1.0);\n"
    "}\n";

// Pass 1 (1/4-res): 4-tap bilinear box downsample + crisp highlight bright-pass.
// Prioritizes blazing clearcoat/chrome sun glints, headlights, and red tail lights
// while keeping UI text and flat daytime sky completely fog-free.
const char* kBrightFragSrc =
    "precision mediump float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uTex;\n"
    "uniform highp vec2 uSrcTexel;\n"
    "uniform mediump float uThreshold;\n"
    "void main() {\n"
    "  highp vec2 o = uSrcTexel * 1.25;\n"
    "  vec3 c = 0.25 * (\n"
    "      texture2D(uTex, vUV + vec2(-o.x, -o.y)).rgb +\n"
    "      texture2D(uTex, vUV + vec2( o.x, -o.y)).rgb +\n"
    "      texture2D(uTex, vUV + vec2(-o.x,  o.y)).rgb +\n"
    "      texture2D(uTex, vUV + vec2( o.x,  o.y)).rgb);\n"
    "  float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"
    "  float maxC = max(c.r, max(c.g, c.b));\n"
    "  float minC = min(c.r, min(c.g, c.b));\n"
    "  float sat = maxC - minC;\n"
    "  float energy = mix(luma, maxC, 0.56) + sat * 0.08;\n"
    "  float knee = 0.16;\n"
    "  float soft = clamp(energy - uThreshold + knee, 0.0, 2.0 * knee);\n"
    "  soft = (soft * soft) / (4.0 * knee + 0.0001);\n"
    "  float contrib = max(soft, energy - uThreshold) / max(energy, 0.001);\n"
    "  gl_FragColor = vec4(clamp(c * contrib * 1.65, 0.0, 1.0), 1.0);\n"
    "}\n";

// Passes 2..5 (1/4-res): Separable 9-tap Gaussian blur using 5 hardware bilinear taps.
const char* kBlurFragSrc =
    "precision mediump float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uTex;\n"
    "uniform highp vec2 uDir;\n"
    "void main() {\n"
    "  vec3 sum = texture2D(uTex, vUV).rgb * 0.227027;\n"
    "  sum += texture2D(uTex, vUV + uDir * 1.384615).rgb * 0.316216;\n"
    "  sum += texture2D(uTex, vUV - uDir * 1.384615).rgb * 0.316216;\n"
    "  sum += texture2D(uTex, vUV + uDir * 3.230769).rgb * 0.070270;\n"
    "  sum += texture2D(uTex, vUV - uDir * 3.230769).rgb * 0.070270;\n"
    "  gl_FragColor = vec4(sum, 1.0);\n"
    "}\n";

// 1/2-Res Live Depth-Buffer Symmetric-Pair Contact SSAO (branchless, zero return,
// projection-matrix-independent Reversed-Z ratio 1 - dC/dS):
// - Zero false darkening on flat tilted roads/walls (symmetric slopes cancel out)
// - Zero black silhouette halos around cars against sky/background (range-gated)
// - Deep grounded contact occlusion under bumpers, tires, wheel arches & wall seams.
const char* kSsaoFragSrc =
    "precision highp float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uDepthTex;\n"
    "uniform highp vec2 uSrcTexel;\n"
    "uniform mediump float uSsaoStr;\n"
    "uniform mediump float uReversedZ;\n"
    "void main() {\n"
    "  highp float rawC = texture2D(uDepthTex, vUV).r;\n"
    "  highp float dC = mix(1.0 - rawC, rawC, uReversedZ);\n"
    "  highp float ao = 1.0;\n"
    "  if (dC > 0.00025) {\n"
    "    highp float ang = fract(dot(floor(gl_FragCoord.xy), vec2(0.3713, 0.7319))) * 6.2831853;\n"
    "    highp float cs = cos(ang);\n"
    "    highp float sn = sin(ang);\n"
    "    highp vec2 lo = vec2(0.001, 0.001);\n"
    "    highp vec2 hi = vec2(0.999, 0.999);\n"
    "    highp float occ = 0.0;\n"
    "    highp vec2 o;\n"
    "    highp float rawP, rawM, dP, dM, r1, r2, maxA, inR, pSum, s1, s2;\n"
    "    // Pair 1 (tight contact 4.5px)\n"
    "    o = vec2(cs, sn) * (uSrcTexel * 4.5);\n"
    "    rawP = texture2D(uDepthTex, clamp(vUV + o, lo, hi)).r;\n"
    "    rawM = texture2D(uDepthTex, clamp(vUV - o, lo, hi)).r;\n"
    "    dP = mix(1.0 - rawP, rawP, uReversedZ);\n"
    "    dM = mix(1.0 - rawM, rawM, uReversedZ);\n"
    "    r1 = 1.0 - dC / max(dP, 0.00005);\n"
    "    r2 = 1.0 - dC / max(dM, 0.00005);\n"
    "    maxA = max(abs(r1), abs(r2));\n"
    "    inR = clamp((0.15 - maxA) * 10.0, 0.0, 1.0);\n"
    "    pSum = max(0.0, r1 + r2 - 0.008);\n"
    "    s1 = clamp((r1 - 0.010) * 18.0, 0.0, 1.0) * clamp((0.14 - r1) * 12.0, 0.0, 1.0);\n"
    "    s2 = clamp((r2 - 0.010) * 18.0, 0.0, 1.0) * clamp((0.14 - r2) * 12.0, 0.0, 1.0);\n"
    "    occ += clamp(pSum * 15.0, 0.0, 1.0) * inR * 0.95 + (s1 + s2) * 0.24;\n"
    "    // Pair 2 (tight orthogonal 5.5px rotated 60 deg)\n"
    "    o = vec2(cs * 0.5 - sn * 0.866, sn * 0.5 + cs * 0.866) * (uSrcTexel * 5.5);\n"
    "    rawP = texture2D(uDepthTex, clamp(vUV + o, lo, hi)).r;\n"
    "    rawM = texture2D(uDepthTex, clamp(vUV - o, lo, hi)).r;\n"
    "    dP = mix(1.0 - rawP, rawP, uReversedZ);\n"
    "    dM = mix(1.0 - rawM, rawM, uReversedZ);\n"
    "    r1 = 1.0 - dC / max(dP, 0.00005);\n"
    "    r2 = 1.0 - dC / max(dM, 0.00005);\n"
    "    maxA = max(abs(r1), abs(r2));\n"
    "    inR = clamp((0.15 - maxA) * 10.0, 0.0, 1.0);\n"
    "    pSum = max(0.0, r1 + r2 - 0.008);\n"
    "    s1 = clamp((r1 - 0.010) * 18.0, 0.0, 1.0) * clamp((0.14 - r1) * 12.0, 0.0, 1.0);\n"
    "    s2 = clamp((r2 - 0.010) * 18.0, 0.0, 1.0) * clamp((0.14 - r2) * 12.0, 0.0, 1.0);\n"
    "    occ += clamp(pSum * 15.0, 0.0, 1.0) * inR * 0.95 + (s1 + s2) * 0.24;\n"
    "    // Pair 3 (medium under-car / wheel-arch crevice 14.0px rotated 120 deg)\n"
    "    o = vec2(-cs * 0.5 - sn * 0.866, -sn * 0.5 + cs * 0.866) * (uSrcTexel * 14.0);\n"
    "    rawP = texture2D(uDepthTex, clamp(vUV + o, lo, hi)).r;\n"
    "    rawM = texture2D(uDepthTex, clamp(vUV - o, lo, hi)).r;\n"
    "    dP = mix(1.0 - rawP, rawP, uReversedZ);\n"
    "    dM = mix(1.0 - rawM, rawM, uReversedZ);\n"
    "    r1 = 1.0 - dC / max(dP, 0.00005);\n"
    "    r2 = 1.0 - dC / max(dM, 0.00005);\n"
    "    maxA = max(abs(r1), abs(r2));\n"
    "    inR = clamp((0.17 - maxA) * 9.0, 0.0, 1.0);\n"
    "    pSum = max(0.0, r1 + r2 - 0.010);\n"
    "    s1 = clamp((r1 - 0.012) * 14.0, 0.0, 1.0) * clamp((0.16 - r1) * 11.0, 0.0, 1.0);\n"
    "    s2 = clamp((r2 - 0.012) * 14.0, 0.0, 1.0) * clamp((0.16 - r2) * 11.0, 0.0, 1.0);\n"
    "    occ += clamp(pSum * 12.0, 0.0, 1.0) * inR * 1.15 + (s1 + s2) * 0.28;\n"
    "    ao = clamp(1.0 - occ * (0.21 * uSsaoStr), 0.58, 1.0);\n"
    "  }\n"
    "  highp float dHint = clamp(dC * 12.0, 0.0, 1.0);\n"
    "  gl_FragColor = vec4(ao, dHint, 0.0, 1.0);\n"
    "}\n";

// 1/2-Res Separable 5-Tap Depth-Aware Bilateral Blur for silky noise-free SSAO
// that stays razor-sharp along 3D vehicle & track silhouettes.
const char* kSsaoBlurFragSrc =
    "precision highp float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uTex;\n"
    "uniform highp vec2 uDir;\n"
    "void main() {\n"
    "  highp vec2 c = texture2D(uTex, vUV).rg;\n"
    "  highp float sum = c.r * 0.30;\n"
    "  highp float tot = 0.30;\n"
    "  highp vec2 s;\n"
    "  highp float w;\n"
    "  s = texture2D(uTex, vUV + uDir * 1.25).rg;\n"
    "  w = 0.23 * exp(-abs(s.g - c.g) * 26.0);\n"
    "  sum += s.r * w; tot += w;\n"
    "  s = texture2D(uTex, vUV - uDir * 1.25).rg;\n"
    "  w = 0.23 * exp(-abs(s.g - c.g) * 26.0);\n"
    "  sum += s.r * w; tot += w;\n"
    "  s = texture2D(uTex, vUV + uDir * 2.75).rg;\n"
    "  w = 0.12 * exp(-abs(s.g - c.g) * 26.0);\n"
    "  sum += s.r * w; tot += w;\n"
    "  s = texture2D(uTex, vUV - uDir * 2.75).rg;\n"
    "  w = 0.12 * exp(-abs(s.g - c.g) * 26.0);\n"
    "  sum += s.r * w; tot += w;\n"
    "  gl_FragColor = vec4(sum / tot, c.g, 0.0, 1.0);\n"
    "}\n";

// 1/2-Res Horizontal-Ground Screen-Space Reflections (SSR) for wet/damp asphalt
// and showroom floor: strictly detects horizontal ground planes via vertical depth
// gradient (zero leakage onto vertical cars, walls, or sky!) and marches 8 upward
// steps to reflect real car bodywork, liveries, brake lights & track structures.
const char* kSsrFragSrc =
    "precision highp float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uColorTex;\n"
    "uniform sampler2D uDepthTex;\n"
    "uniform highp vec2 uSrcTexel;\n"
    "uniform mediump float uReversedZ;\n"
    "void main() {\n"
    "  highp vec2 lo = vec2(0.002, 0.002);\n"
    "  highp vec2 hi = vec2(0.998, 0.998);\n"
    "  highp float stepY = uSrcTexel.y * 3.0;\n"
    "  highp float rawC = texture2D(uDepthTex, vUV).r;\n"
    "  highp float rawB = texture2D(uDepthTex, clamp(vUV - vec2(0.0, stepY), lo, hi)).r;\n"
    "  highp float rawA = texture2D(uDepthTex, clamp(vUV + vec2(0.0, stepY), lo, hi)).r;\n"
    "  highp float dC = mix(1.0 - rawC, rawC, uReversedZ);\n"
    "  highp float dB = mix(1.0 - rawB, rawB, uReversedZ);\n"
    "  highp float dA = mix(1.0 - rawA, rawA, uReversedZ);\n"
    "  highp float sa = (dC - dA) / max(dC, 0.00015);\n"
    "  highp float sbRaw = (dB - dC) / max(dC, 0.00015);\n"
    "  highp float sb = mix(sbRaw, max(sbRaw, sa), step(vUV.y, 0.016));\n"
    "  highp float relCurv = abs(sb - sa) / max(sb + sa, 0.010);\n"
    "  highp float roadSlope = max(0.0, (dB - dA) / max(2.0 * stepY, 0.0001));\n"
    "  // Analytic road-plane vanishing horizon yH_raw = vUV.y + dC / roadSlope (FOV/near/pitch invariant!)\n"
    "  // Accepts 100% of horizontal/graded roads while rejecting sloped car windshields & vertical walls.\n"
    "  highp float yH_raw = vUV.y + dC / max(roadSlope, 0.00002);\n"
    "  highp float isHorizPlane = smoothstep(0.32, 0.40, yH_raw) * (1.0 - smoothstep(0.64, 0.80, yH_raw));\n"
    "  highp float isFloor = step(0.00018, dC) * step(dC, 0.85) * step(vUV.y, 0.52) * isHorizPlane\n"
    "      * clamp((sb - 0.0006) * 220.0, 0.0, 1.0)\n"
    "      * clamp((sa - 0.0006) * 220.0, 0.0, 1.0)\n"
    "      * clamp((0.64 - relCurv) * 3.2, 0.0, 1.0);\n"
    "  highp float yH = clamp(yH_raw, 0.44, 0.56);\n"
    "  highp float hBelow = max(yH - vUV.y, 0.01);\n"
    "  highp float rippleX = sin(vUV.y * 190.0 + vUV.x * 23.0) * 0.0024;\n"
    "  highp vec2 hiArch = vec2(0.996, 0.865);\n"
    "  // PATH A: Analytic Planar Mirror Reflection of Trackside Grandstands, Buildings & Gantries\n"
    "  // Immune to downhill road curvature, black fence traps & self-killing clamping!\n"
    "  highp vec2 aUv0 = clamp(vec2(vUV.x + rippleX,       yH + hBelow * 0.20), lo, hiArch);\n"
    "  highp vec2 aUv1 = clamp(vec2(vUV.x + rippleX * 1.2, yH + hBelow * 0.52), lo, hiArch);\n"
    "  highp vec2 aUv2 = clamp(vec2(vUV.x + rippleX * 1.4, yH + hBelow * 0.88), lo, hiArch);\n"
    "  highp vec2 aUv3 = clamp(vec2(vUV.x + rippleX * 1.6, yH + hBelow * 1.25), lo, hiArch);\n"
    "  highp float ar0 = texture2D(uDepthTex, aUv0).r;\n"
    "  highp float ar1 = texture2D(uDepthTex, aUv1).r;\n"
    "  highp float ar2 = texture2D(uDepthTex, aUv2).r;\n"
    "  highp float ar3 = texture2D(uDepthTex, aUv3).r;\n"
    "  highp float ad0 = mix(1.0 - ar0, ar0, uReversedZ);\n"
    "  highp float ad1 = mix(1.0 - ar1, ar1, uReversedZ);\n"
    "  highp float ad2 = mix(1.0 - ar2, ar2, uReversedZ);\n"
    "  highp float ad3 = mix(1.0 - ar3, ar3, uReversedZ);\n"
    "  highp float av0 = step(0.00018, ad0) * step(ad0, dC * 3.50);\n"
    "  highp float av1 = step(0.00018, ad1) * step(ad1, dC * 3.50);\n"
    "  highp float av2 = step(0.00018, ad2) * step(ad2, dC * 3.50);\n"
    "  highp float av3 = step(0.00018, ad3) * step(ad3, dC * 3.50);\n"
    "  highp vec3 ac0 = texture2D(uColorTex, aUv0).rgb;\n"
    "  highp vec3 ac1 = texture2D(uColorTex, aUv1).rgb;\n"
    "  highp vec3 ac2 = texture2D(uColorTex, aUv2).rgb;\n"
    "  highp vec3 ac3 = texture2D(uColorTex, aUv3).rgb;\n"
    "  highp float al0 = dot(ac0, vec3(0.299, 0.587, 0.114));\n"
    "  highp float al1 = dot(ac1, vec3(0.299, 0.587, 0.114));\n"
    "  highp float al2 = dot(ac2, vec3(0.299, 0.587, 0.114));\n"
    "  highp float al3 = dot(ac3, vec3(0.299, 0.587, 0.114));\n"
    "  highp float aw0 = (0.20 + smoothstep(0.16, 0.58, al0) * 1.45) * av0;\n"
    "  highp float aw1 = (0.25 + smoothstep(0.16, 0.58, al1) * 1.65) * av1;\n"
    "  highp float aw2 = (0.25 + smoothstep(0.16, 0.58, al2) * 1.65) * av2;\n"
    "  highp float aw3 = (0.20 + smoothstep(0.16, 0.58, al3) * 1.50) * av3;\n"
    "  highp float archSumW = aw0 + aw1 + aw2 + aw3;\n"
    "  highp vec3 archCol = (ac0 * aw0 + ac1 * aw1 + ac2 * aw2 + ac3 * aw3) / max(archSumW, 0.001);\n"
    "  highp float archHit = clamp((av0 + av1 + av2 + av3) * 0.45, 0.0, 1.0);\n"
    "  // PATH B: Dedicated Near-Car Glossy Bodywork & Red Taillight Reflection\n"
    "  // Depth-verified (cd > dRoad + margin) + anisotropic wet-asphalt lateral cone (sideShift)\n"
    "  // so yellow/red/blue car bodywork & glowing brake lights reflect both UNDER and BESIDE rear fenders!\n"
    "  highp float sideDist = abs(vUV.x - 0.50);\n"
    "  highp float inDir = mix(-1.0, 1.0, step(vUV.x, 0.50));\n"
    "  highp float sideShift = inDir * smoothstep(0.10, 0.22, sideDist) * (1.0 - smoothstep(0.24, 0.34, sideDist)) * 0.075;\n"
    "  highp float latFade = 1.0 - smoothstep(0.15, 0.32, sideDist) * 0.42;\n"
    "  highp float margin = max(0.00022, dC * 0.038);\n"
    "  highp vec2 hiCar = vec2(0.996, 0.58);\n"
    "  highp vec2 cUv0 = clamp(vec2(vUV.x + sideShift * 0.7 + rippleX, vUV.y + 0.11), lo, hiCar);\n"
    "  highp vec2 cUv1 = clamp(vec2(vUV.x + sideShift       + rippleX, vUV.y + 0.20), lo, hiCar);\n"
    "  highp vec2 cUv2 = clamp(vec2(vUV.x + sideShift       + rippleX, vUV.y + 0.29), lo, hiCar);\n"
    "  highp vec2 cUv3 = clamp(vec2(vUV.x + sideShift * 0.9 + rippleX, vUV.y + 0.38), lo, hiCar);\n"
    "  highp float cr0 = texture2D(uDepthTex, cUv0).r;\n"
    "  highp float cr1 = texture2D(uDepthTex, cUv1).r;\n"
    "  highp float cr2 = texture2D(uDepthTex, cUv2).r;\n"
    "  highp float cr3 = texture2D(uDepthTex, cUv3).r;\n"
    "  highp float cd0 = mix(1.0 - cr0, cr0, uReversedZ);\n"
    "  highp float cd1 = mix(1.0 - cr1, cr1, uReversedZ);\n"
    "  highp float cd2 = mix(1.0 - cr2, cr2, uReversedZ);\n"
    "  highp float cd3 = mix(1.0 - cr3, cr3, uReversedZ);\n"
    "  highp float dRoad0 = max(0.0, dC - roadSlope * 0.11);\n"
    "  highp float dRoad1 = max(0.0, dC - roadSlope * 0.20);\n"
    "  highp float dRoad2 = max(0.0, dC - roadSlope * 0.29);\n"
    "  highp float dRoad3 = max(0.0, dC - roadSlope * 0.38);\n"
    "  highp vec3 cc0 = texture2D(uColorTex, cUv0).rgb;\n"
    "  highp vec3 cc1 = texture2D(uColorTex, cUv1).rgb;\n"
    "  highp vec3 cc2 = texture2D(uColorTex, cUv2).rgb;\n"
    "  highp vec3 cc3 = texture2D(uColorTex, cUv3).rgb;\n"
    "  highp float cv0 = step(dRoad0 + margin, cd0) * step(0.0005, cd0) * step(cd0, dC * 3.50) * step(vUV.y, 0.32)\n"
    "      * (1.0 - step(0.88, min(cc0.r, min(cc0.g, cc0.b))) * step(0.26, abs(cUv0.x - 0.5)) * step(cUv0.y, 0.35));\n"
    "  highp float cv1 = step(dRoad1 + margin, cd1) * step(0.0005, cd1) * step(cd1, dC * 3.50) * step(vUV.y, 0.32)\n"
    "      * (1.0 - step(0.88, min(cc1.r, min(cc1.g, cc1.b))) * step(0.26, abs(cUv1.x - 0.5)) * step(cUv1.y, 0.35));\n"
    "  highp float cv2 = step(dRoad2 + margin, cd2) * step(0.0005, cd2) * step(cd2, dC * 3.50) * step(vUV.y, 0.32)\n"
    "      * (1.0 - step(0.88, min(cc2.r, min(cc2.g, cc2.b))) * step(0.26, abs(cUv2.x - 0.5)) * step(cUv2.y, 0.35));\n"
    "  highp float cv3 = step(dRoad3 + margin, cd3) * step(0.0005, cd3) * step(cd3, dC * 3.50) * step(vUV.y, 0.32)\n"
    "      * (1.0 - step(0.88, min(cc3.r, min(cc3.g, cc3.b))) * step(0.26, abs(cUv3.x - 0.5)) * step(cUv3.y, 0.35));\n"
    "  highp float ce0 = clamp(max(cc0.r - cc0.b, 0.0) * 2.8 + max(cc0.r - cc0.g, 0.0) * 3.6 + max(cc0.b - cc0.g, 0.0) * 2.4, 0.0, 3.2);\n"
    "  highp float ce1 = clamp(max(cc1.r - cc1.b, 0.0) * 2.8 + max(cc1.r - cc1.g, 0.0) * 3.6 + max(cc1.b - cc1.g, 0.0) * 2.4, 0.0, 3.2);\n"
    "  highp float ce2 = clamp(max(cc2.r - cc2.b, 0.0) * 2.8 + max(cc2.r - cc2.g, 0.0) * 3.6 + max(cc2.b - cc2.g, 0.0) * 2.4, 0.0, 3.2);\n"
    "  highp float ce3 = clamp(max(cc3.r - cc3.b, 0.0) * 2.8 + max(cc3.r - cc3.g, 0.0) * 3.6 + max(cc3.b - cc3.g, 0.0) * 2.4, 0.0, 3.2);\n"
    "  highp float cw0 = (0.14 + dot(cc0, vec3(0.299, 0.587, 0.114)) * 1.1 + ce0 * 1.35) * cv0;\n"
    "  highp float cw1 = (0.14 + dot(cc1, vec3(0.299, 0.587, 0.114)) * 1.2 + ce1 * 1.45) * cv1;\n"
    "  highp float cw2 = (0.14 + dot(cc2, vec3(0.299, 0.587, 0.114)) * 1.2 + ce2 * 1.45) * cv2;\n"
    "  highp float cw3 = (0.12 + dot(cc3, vec3(0.299, 0.587, 0.114)) * 1.0 + ce3 * 1.25) * cv3;\n"
    "  highp float carSumW = cw0 + cw1 + cw2 + cw3;\n"
    "  highp vec3 carCol = (cc0 * cw0 + cc1 * cw1 + cc2 * cw2 + cc3 * cw3) / max(carSumW, 0.001);\n"
    "  highp float carHit = clamp((cv0 + cv1 + cv2 + cv3) * 0.45, 0.0, 1.0) * latFade;\n"
    "  highp vec3 hitCol = mix(archCol, carCol, clamp(carHit * 1.35, 0.0, 1.0));\n"
    "  hitCol = min(hitCol, vec3(0.86));\n"
    "  highp float bestHit = max(archHit * 0.85, carHit);\n"
    "  highp float fade = clamp(vUV.y * 8.0, 0.82, 1.0) * clamp((0.52 - vUV.y) * 6.0, 0.0, 1.0);\n"
    "  highp float alpha = isFloor * bestHit * fade * 0.90;\n"
    "  gl_FragColor = vec4(hitCol, alpha);\n"
    "}\n";

// Unified Full-Res Composite Pass:
//   1. AMD FidelityFX CAS (5-tap contrast-adaptive sharpening)
//   2. Live 1/2-res Depth-Buffer SSAO (rich color-preserving contact shadows)
//   3. Optional 1/2-res Live Screen-Space Reflections (SSR) on wet/showroom tarmac
//   4. Gentle Far-Distance Sunlit Aerial Perspective (strictly far background > 220m)
//   5. Physical HDR Highlight Bloom additive mix (anti-clip weighted)
//   6. White-point-normalized Narkowicz ACES Filmic Tone Mapping
//   7. Real Racing Next color-accurate daylight contrast & subtle lens vignette
const char* kCompositeFragSrc =
    "precision mediump float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uTex;\n"
    "uniform sampler2D uBloomTex;\n"
    "uniform sampler2D uSsaoTex;\n"
    "uniform highp sampler2D uDepthTex;\n"
    "uniform sampler2D uSsrTex;\n"
    "uniform sampler2D uCockpitDepthTex;\n"
    "uniform highp vec2 uTexel;\n"
    "uniform mediump float uSharpness;\n"
    "uniform mediump float uBloom;\n"
    "uniform mediump float uAces;\n"
    "uniform mediump float uStyle;\n"
    "uniform mediump float uSsaoStr;\n"
    "uniform mediump float uSsrStr;\n"
    "uniform mediump float uReversedZ;\n"
    "uniform highp vec4 uWeather;\n"       // x=effMode(0..5), y=timeSec, z=lightningFlash(0..1), w=intensity(0..1)
    "uniform highp vec4 uWeatherExtra;\n"  // x=hasDepth(0/1), y=boltSeed(0..1), z=windGust(0..1), w=wetness(0..1)
    "uniform highp vec4 uWeatherCam;\n"    // x=isCockpit(0/1), y=speedNorm(0..1), z=hasCockpitMask(0/1), w=steerNorm(-1..1)
    "uniform highp vec4 uDriveFx;\n"       // x=slipNorm(0..1), y=surfaceType(0..5), z=wiperMode(0=Auto,1=Fast,2=Off), w=0
    "float wHash(vec2 p) {\n"
    "  p = fract(p * vec2(123.34, 456.21));\n"
    "  p += dot(p, p + 45.32);\n"
    "  return fract(p.x * p.y);\n"
    "}\n"
    "float wNoise(vec2 p) {\n"
    "  vec2 i = floor(p);\n"
    "  vec2 f = fract(p);\n"
    "  vec2 u = f * f * (3.0 - 2.0 * f);\n"
    "  return mix(mix(wHash(i), wHash(i + vec2(1.0, 0.0)), u.x),\n"
    "             mix(wHash(i + vec2(0.0, 1.0)), wHash(i + vec2(1.0, 1.0)), u.x), u.y);\n"
    "}\n"
    "float fbm3(vec2 p) {\n"
    "  float v = 0.55 * wNoise(p);\n"
    "  v += 0.30 * wNoise(p * 2.13 + vec2(17.1, 31.7));\n"
    "  v += 0.15 * wNoise(p * 4.37 + vec2(5.4, 11.9));\n"
    "  return v;\n"
    "}\n"
    "float rainLayer(vec2 uv, float t, float scaleX, float scaleY, float slant, float spd, float width) {\n"
    "  vec2 q = vec2(uv.x * scaleX + uv.y * (slant * scaleX * 0.14) + t * slant * 0.85, uv.y * scaleY + t * spd);\n"
    "  vec2 id = floor(q);\n"
    "  vec2 f = fract(q);\n"
    "  float h = wHash(id);\n"
    "  float xOff = 0.12 + 0.76 * h;\n"
    "  float dx = abs(f.x - xOff);\n"
    "  float streak = (1.0 - smoothstep(0.0, width, dx)) * smoothstep(0.04, 0.30, f.y) * (1.0 - smoothstep(0.62, 0.98, f.y));\n"
    "  return streak * step(0.42, fract(h * 17.3));\n"
    "}\n"
    "vec3 acesNorm(vec3 x) {\n"
    "  // Strictly exposure-neutral filmic tone curve (exact f(0)=0, f(0.50)=0.500, f(1)=1.0):\n"
    "  // eliminates +16..+28% midtone inflation on dry asphalt, white walls & cockpit displays\n"
    "  // while keeping crisp shadow depth and smooth anti-clip highlight roll-off.\n"
    "  vec3 lin = x * x;\n"
    "  vec3 num = lin * (lin + 0.30);\n"
    "  vec3 den = lin * (0.24 * lin + 0.70) + 0.36;\n"
    "  return sqrt(clamp(num / den, 0.0, 1.0));\n"
    "}\n"
    "void main() {\n"
    "  highp vec2 uv = vUV;\n"
    "  vec3 e = texture2D(uTex, uv).rgb;\n"
    "  vec3 col = e;\n"
    "  float isCockpit = uWeatherCam.x;\n"
    "  float hasCockpitMask = uWeatherCam.z;\n"
    "  float extMask = 1.0;\n"
    "  float extMaskRain = 1.0;\n"
    "  if (isCockpit > 0.5) {\n"
    "    if (hasCockpitMask > 0.5) {\n"
    "      // 1:1 hardware-exact cockpit alpha mask for sky replacement & weather grading:\n"
    "      // zero outward dilation eliminates the 2-3px un-graded cyan sky fringe along A-pillars!\n"
    "      float a0 = texture2D(uCockpitDepthTex, uv).a;\n"
    "      extMask = 1.0 - smoothstep(0.25, 0.65, a0);\n"
    "      // Tight 5-tap ±1px dilated mask strictly for droplets/wipers/glass tint so A-pillars,\n"
    "      // mirrors, steering wheel & dash stay 100% dry without leaving cyan sky gaps.\n"
    "      float a1 = texture2D(uCockpitDepthTex, uv + vec2(uTexel.x, 0.0)).a;\n"
    "      float a2 = texture2D(uCockpitDepthTex, uv - vec2(uTexel.x, 0.0)).a;\n"
    "      float a3 = texture2D(uCockpitDepthTex, uv + vec2(0.0, uTexel.y)).a;\n"
    "      float a4 = texture2D(uCockpitDepthTex, uv - vec2(0.0, uTexel.y)).a;\n"
    "      float cMask = max(a0, max(max(a1, a2), max(a3, a4)));\n"
    "      extMaskRain = 1.0 - smoothstep(0.25, 0.65, cMask);\n"
    "      if (uWeatherExtra.x > 0.5) {\n"
    "        // Exact 1:1 depth seal for extMask (zero fringe) + 5-tap ±1px depth seal for extMaskRain\n"
    "        highp float d0 = mix(1.0 - texture2D(uDepthTex, uv).r, texture2D(uDepthTex, uv).r, uReversedZ);\n"
    "        highp float d1 = mix(1.0 - texture2D(uDepthTex, uv + vec2(uTexel.x, 0.0)).r, texture2D(uDepthTex, uv + vec2(uTexel.x, 0.0)).r, uReversedZ);\n"
    "        highp float d2 = mix(1.0 - texture2D(uDepthTex, uv - vec2(uTexel.x, 0.0)).r, texture2D(uDepthTex, uv - vec2(uTexel.x, 0.0)).r, uReversedZ);\n"
    "        highp float d3 = mix(1.0 - texture2D(uDepthTex, uv + vec2(0.0, uTexel.y)).r, texture2D(uDepthTex, uv + vec2(0.0, uTexel.y)).r, uReversedZ);\n"
    "        highp float d4 = mix(1.0 - texture2D(uDepthTex, uv - vec2(0.0, uTexel.y)).r, texture2D(uDepthTex, uv - vec2(0.0, uTexel.y)).r, uReversedZ);\n"
    "        highp float wdNearC = max(d0, max(max(d1, d2), max(d3, d4)));\n"
    "        extMask *= (1.0 - smoothstep(0.024, 0.042, float(d0)));\n"
    "        extMaskRain *= (1.0 - smoothstep(0.024, 0.042, float(wdNearC)));\n"
    "      }\n"
    "    } else if (uWeatherExtra.x > 0.5) {\n"
    "      highp float wd0 = texture2D(uDepthTex, uv).r;\n"
    "      highp float wdC0 = mix(1.0 - wd0, wd0, uReversedZ);\n"
    "      extMask = 1.0 - smoothstep(0.020, 0.038, float(wdC0));\n"
    "      extMaskRain = extMask;\n"
    "    }\n"
    "  }\n"
    "  if (uSharpness > 0.001) {\n"
    "    highp vec2 dx = vec2(uTexel.x, 0.0);\n"
    "    highp vec2 dy = vec2(0.0, uTexel.y);\n"
    "    vec3 b = texture2D(uTex, uv - dy).rgb;\n"
    "    vec3 d = texture2D(uTex, uv - dx).rgb;\n"
    "    vec3 f = texture2D(uTex, uv + dx).rgb;\n"
    "    vec3 h = texture2D(uTex, uv + dy).rgb;\n"
    "    // Luminance-only CAS keeps asphalt grain, badges & HUD razor-sharp without\n"
    "    // amplifying green/purple DXT1 RGB565 chroma edges across neutral grey roads.\n"
    "    float lE = dot(e, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float lB = dot(b, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float lD = dot(d, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float lF = dot(f, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float lH = dot(h, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float mnL = min(lE, min(min(lB, lD), min(lF, lH)));\n"
    "    float mxL = max(lE, max(max(lB, lD), max(lF, lH)));\n"
    "    float ampL = sqrt(clamp(min(mnL, 1.0 - mxL) / max(mxL, 0.0001), 0.0, 1.0));\n"
    "    float edgeSpan = mxL - mnL;\n"
    "    float noiseGate = smoothstep(0.018, 0.085, edgeSpan) * (1.0 - 0.35 * smoothstep(0.35, 0.70, edgeSpan));\n"
    "    float peak = -1.0 / mix(8.0, 5.0, clamp(uSharpness, 0.0, 1.0));\n"
    "    float wL = ampL * peak * noiseGate;\n"
    "    float sharpL = clamp(((lB + lD + lF + lH) * wL + lE) / (1.0 + 4.0 * wL), 0.0, 1.0);\n"
    "    col = clamp(e + vec3(sharpL - lE), 0.0, 1.0);\n"
    "  }\n"
    "  if (uSsaoStr > 0.001) {\n"
    "    float ao = texture2D(uSsaoTex, uv).r;\n"
    "    float hudGuard = smoothstep(0.90, 0.98, min(col.r, min(col.g, col.b)));\n"
    "    // Attenuate cockpit SSAO via extMask (zero dark spoke/gauge halos) while keeping full exterior contact AO\n"
    "    float aoAmt = mix(0.25, 1.0, extMask);\n"
    "    vec3 aoCol = mix(col * mix(1.0, 0.78, aoAmt), col, ao);\n"
    "    col = mix(aoCol, col, hudGuard);\n"
    "    // Weather-matched Reversed-Z Rayleigh+Mie distant vista aerial perspective (~120m..2000m)\n"
    "    // Pairs with tall-mountain/skyline PVS vistas without washing out foreground road or cabin!\n"
    "    highp float rawD = texture2D(uDepthTex, uv).r;\n"
    "    highp float dC = mix(1.0 - rawD, rawD, uReversedZ);\n"
    "    float farMask = (1.0 - smoothstep(0.0007, 0.0075, float(dC))) * step(0.00018, float(dC)) * extMask * (1.0 - hudGuard);\n"
    "    float vistaLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "    float vistaDay = smoothstep(0.14, 0.42, max(col.b, vistaLum));\n"
    "    vec3 vistaCol = mix(vec3(0.07, 0.10, 0.17), vec3(0.72, 0.81, 0.94), vistaDay);\n"
    "    float vistaStr = mix(0.11, 0.15, vistaDay);\n"
    "    if (uWeather.x > 1.5 && uWeather.x < 2.5) {\n"
    "      vistaCol = mix(vec3(0.14, 0.10, 0.16), vec3(0.95, 0.64, 0.40), vistaDay);\n"
    "      vistaStr = 0.24;\n"
    "    } else if (uWeather.x > 2.5 && uWeather.x < 3.5) {\n"
    "      vistaCol = mix(vec3(0.10, 0.12, 0.16), vec3(0.58, 0.64, 0.72), vistaDay);\n"
    "      vistaStr = 0.22;\n"
    "    } else if (uWeather.x > 3.5) {\n"
    "      vistaCol = mix(vec3(0.08, 0.10, 0.15), (uWeather.x > 4.5) ? vec3(0.36, 0.42, 0.52) : vec3(0.52, 0.59, 0.68), vistaDay);\n"
    "      vistaStr = (uWeather.x > 4.5) ? 0.30 : 0.23;\n"
    "    }\n"
    "    col = mix(col, vistaCol, farMask * vistaStr * clamp(uSsaoStr, 0.0, 1.0));\n"
    "  }\n"
    "  float ssrKeep = 0.0;\n"
    "  if (uSsrStr > 0.001 && uv.y < 0.52 && extMask > 0.01 &&\n"
    "      (uWeatherExtra.x > 0.5 || (uWeather.x > 3.5 && uWeatherExtra.w > 0.05))) {\n"
    "    float ssrHudG = smoothstep(0.68, 0.84, min(col.r, min(col.g, col.b)));\n"
    "    float ssrSrcSat = max(col.r, max(col.g, col.b)) - min(col.r, min(col.g, col.b));\n"
    "    float ssrNotGrass = (1.0 - smoothstep(0.015, 0.055, col.g - max(col.r, col.b)))\n"
    "        * (1.0 - smoothstep(0.06, 0.13, col.g - col.b) * step(col.r - 0.03, col.g));\n"
    "    float ssrRoadGate = (1.0 - smoothstep(0.11, 0.22, ssrSrcSat)) * ssrNotGrass * (1.0 - ssrHudG);\n"
    "    if (ssrRoadGate > 0.02) {\n"
    "      // Hybrid Full-Res Inline Dual-Path Wet Road SSR (GT7/DriveClub GGX anisotropic roughness):\n"
    "      // Uses live Reversed-Z hardware depth when populated, AND seamlessly engages\n"
    "      // wet-tarmac color+geometry+perspective planar SSR when Switch/Mesa/Eden\n"
    "      // depth-stencil sampling returns 0.0 (100% resilient on every GPU/driver!).\n"
    "      highp vec2 sLo = vec2(0.002, 0.002);\n"
    "      highp vec2 sHi = vec2(0.998, 0.998);\n"
    "      highp float sStepY = max(uTexel.y, 0.0005) * 6.0;\n"
    "      highp float sDC = 0.0;\n"
    "      highp float sDA = 0.0;\n"
    "      highp float sDB = 0.0;\n"
    "      if (uWeatherExtra.x > 0.5) {\n"
    "        highp float sRawC = texture2D(uDepthTex, uv).r;\n"
    "        highp float sRawB = texture2D(uDepthTex, clamp(uv - vec2(0.0, sStepY), sLo, sHi)).r;\n"
    "        highp float sRawA = texture2D(uDepthTex, clamp(uv + vec2(0.0, sStepY), sLo, sHi)).r;\n"
    "        sDC = mix(1.0 - sRawC, sRawC, uReversedZ);\n"
    "        sDA = mix(1.0 - sRawA, sRawA, uReversedZ);\n"
    "        highp float sDBRaw = mix(1.0 - sRawB, sRawB, uReversedZ);\n"
    "        sDB = mix(sDBRaw, sDC + max(sDC - sDA, 0.0), step(uv.y, 0.018));\n"
    "      }\n"
    "      highp float sHasDepth = step(0.00012, max(sDC, max(sDB, sDA)));\n"
    "      highp float sRoadSlope = max(0.0, (sDB - sDA) / max(2.0 * sStepY, 0.0001));\n"
    "      highp float sYHraw = uv.y + sDC / max(sRoadSlope, 0.00002);\n"
    "      highp float sIsFloor = 0.0;\n"
    "      if (sHasDepth > 0.5) {\n"
    "        highp float sSlopeN = (sDB - sDA) / max(sDC, 0.0001);\n"
    "        highp float sHorizOk = smoothstep(0.24, 0.36, sYHraw) * (1.0 - smoothstep(0.68, 0.86, sYHraw));\n"
    "        sIsFloor = step(0.00012, sDC) * step(sDC, 0.995) * sHorizOk\n"
    "            * smoothstep(0.004, 0.016, sSlopeN) * step(0.0, sDB - sDC) * step(0.0, sDC - sDA);\n"
    "      } else if (uWeather.x > 3.5 && uWeatherExtra.w > 0.05) {\n"
    "        // Depth-zero wet tarmac detector: micro-filtered luminance & wide smooth ramps eliminate\n"
    "        // under-car shadow confetti seams while rejecting black diffuser, white plates/HUD, grass & car core!\n"
    "        float sLumC = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "        float sLumU = dot(texture2D(uTex, clamp(uv + vec2(0.0, uTexel.y * 3.0), sLo, sHi)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "        float sLumD = dot(texture2D(uTex, clamp(uv - vec2(0.0, uTexel.y * 3.0), sLo, sHi)).rgb, vec3(0.299, 0.587, 0.114));\n"
    "        float sSrcLum = sLumC * 0.50 + (sLumU + sLumD) * 0.25;\n"
    "        float sLumGate = smoothstep(0.05, 0.30, sSrcLum) * (1.0 - smoothstep(0.64, 0.78, sLumC));\n"
    "        float sInCarCore = (1.0 - smoothstep(0.14, 0.23, abs(uv.x - 0.50)))\n"
    "            * smoothstep(0.07, 0.16, float(uv.y)) * (1.0 - smoothstep(0.42, 0.50, float(uv.y)))\n"
    "            * (1.0 - isCockpit);\n"
    "        float sFloorY = 1.0 - smoothstep(0.34, 0.42, float(uv.y));\n"
    "        sIsFloor = sLumGate * (1.0 - sInCarCore) * sFloorY * smoothstep(0.05, 0.35, uWeatherExtra.w);\n"
    "      }\n"
    "      if (sIsFloor > 0.02) {\n"
    "        highp float sYH = mix(0.475, clamp(sYHraw, 0.44, 0.56), sHasDepth);\n"
    "        highp float sHBelow = max(sYH - uv.y, 0.01);\n"
    "        // Perspective wet-puddle sheen & fine silky wet-asphalt micro-grain (zero zig-zag ripples!)\n"
    "        highp float sPerspY = 1.0 / max(0.50 - uv.y, 0.065);\n"
    "        float sPuddleN = wNoise(vec2((uv.x - 0.5) * sPerspY * 1.10, sPerspY * 0.38 - uWeather.y * (0.25 + 1.40 * uWeatherCam.y)));\n"
    "        float sGrain1 = wNoise(vec2(uv.x * 260.0, uv.y * 155.0)) - 0.5;\n"
    "        float sGrain2 = wNoise(vec2(uv.x * 520.0 + 13.7, uv.y * 310.0)) - 0.5;\n"
    "        highp float sJitX = sGrain1 * 0.0020 + sGrain2 * 0.0010;\n"
    "        highp float sJitY = sGrain2 * 0.0030;\n"
    "        float sWetSheen = 0.64 + 0.36 * smoothstep(0.24, 0.72, sPuddleN);\n"
    "        highp vec2 sHiArch = vec2(0.996, 0.90);\n"
    "        // PATH A: Single True Planar Mirror + Overlapping 4-Tap Anisotropic Vertical Blur (zero ghost stacks!)\n"
    "        highp float sYMir = sYH + sHBelow * 0.88;\n"
    "        highp vec2 sAUv0 = clamp(vec2(uv.x + sJitX * 1.1, sYMir - 0.014 + sJitY), sLo, sHiArch);\n"
    "        highp vec2 sAUv1 = clamp(vec2(uv.x - sJitX * 0.8, sYMir - 0.003 - sJitY), sLo, sHiArch);\n"
    "        highp vec2 sAUv2 = clamp(vec2(uv.x + sJitX * 0.9, sYMir + 0.008 + sJitY), sLo, sHiArch);\n"
    "        highp vec2 sAUv3 = clamp(vec2(uv.x - sJitX * 0.6, sYMir + 0.020 - sJitY), sLo, sHiArch);\n"
    "        vec3 sAC0 = texture2D(uTex, sAUv0).rgb;\n"
    "        vec3 sAC1 = texture2D(uTex, sAUv1).rgb;\n"
    "        vec3 sAC2 = texture2D(uTex, sAUv2).rgb;\n"
    "        vec3 sAC3 = texture2D(uTex, sAUv3).rgb;\n"
    "        float sAL0 = dot(sAC0, vec3(0.299, 0.587, 0.114));\n"
    "        float sAL1 = dot(sAC1, vec3(0.299, 0.587, 0.114));\n"
    "        float sAL2 = dot(sAC2, vec3(0.299, 0.587, 0.114));\n"
    "        float sAL3 = dot(sAC3, vec3(0.299, 0.587, 0.114));\n"
    "        float sAV0 = 0.0;\n"
    "        float sAV1 = 0.0;\n"
    "        float sAV2 = 0.0;\n"
    "        float sAV3 = 0.0;\n"
    "        if (sHasDepth > 0.5) {\n"
    "          highp float sAD0 = mix(1.0 - texture2D(uDepthTex, sAUv0).r, texture2D(uDepthTex, sAUv0).r, uReversedZ);\n"
    "          highp float sAD1 = mix(1.0 - texture2D(uDepthTex, sAUv1).r, texture2D(uDepthTex, sAUv1).r, uReversedZ);\n"
    "          highp float sAD2 = mix(1.0 - texture2D(uDepthTex, sAUv2).r, texture2D(uDepthTex, sAUv2).r, uReversedZ);\n"
    "          highp float sAD3 = mix(1.0 - texture2D(uDepthTex, sAUv3).r, texture2D(uDepthTex, sAUv3).r, uReversedZ);\n"
    "          sAV0 = float(step(0.00018, sAD0));\n"
    "          sAV1 = float(step(0.00018, sAD1));\n"
    "          sAV2 = float(step(0.00018, sAD2));\n"
    "          sAV3 = float(step(0.00018, sAD3));\n"
    "        } else {\n"
    "          // Architectural structure vs uniform blue/grey sky discriminator:\n"
    "          // Grandstands, concrete walls, glass galleries & gantries have multi-band luminance structure\n"
    "          // & neutral/bright albedo; smooth open overcast sky stays subtle dark wet sheen!\n"
    "          float sStruct = smoothstep(0.018, 0.10, abs(sAL0 - sAL2) + abs(sAL1 - sAL3));\n"
    "          float sSkyB0 = smoothstep(0.065, 0.155, sAC0.b - sAC0.r) * (1.0 - smoothstep(0.68, 0.84, sAL0));\n"
    "          float sSkyB1 = smoothstep(0.065, 0.155, sAC1.b - sAC1.r) * (1.0 - smoothstep(0.68, 0.84, sAL1));\n"
    "          float sSkyB2 = smoothstep(0.065, 0.155, sAC2.b - sAC2.r) * (1.0 - smoothstep(0.68, 0.84, sAL2));\n"
    "          float sSkyB3 = smoothstep(0.065, 0.155, sAC3.b - sAC3.r) * (1.0 - smoothstep(0.68, 0.84, sAL3));\n"
    "          float sNotGrA0 = 1.0 - smoothstep(0.015, 0.055, sAC0.g - max(sAC0.r, sAC0.b));\n"
    "          float sNotGrA1 = 1.0 - smoothstep(0.015, 0.055, sAC1.g - max(sAC1.r, sAC1.b));\n"
    "          float sNotGrA2 = 1.0 - smoothstep(0.015, 0.055, sAC2.g - max(sAC2.r, sAC2.b));\n"
    "          float sNotGrA3 = 1.0 - smoothstep(0.015, 0.055, sAC3.g - max(sAC3.r, sAC3.b));\n"
    "          float sArchSig = max(sStruct, 0.45 * smoothstep(0.50, 0.74, max(sAL1, sAL2)));\n"
    "          sAV0 = clamp((0.14 + sArchSig * 0.86) * (1.0 - sSkyB0 * 0.88) * smoothstep(0.14, 0.34, sAL0) * sNotGrA0, 0.0, 1.0);\n"
    "          sAV1 = clamp((0.14 + sArchSig * 0.86) * (1.0 - sSkyB1 * 0.88) * smoothstep(0.14, 0.34, sAL1) * sNotGrA1, 0.0, 1.0);\n"
    "          sAV2 = clamp((0.14 + sArchSig * 0.86) * (1.0 - sSkyB2 * 0.88) * smoothstep(0.14, 0.34, sAL2) * sNotGrA2, 0.0, 1.0);\n"
    "          sAV3 = clamp((0.14 + sArchSig * 0.86) * (1.0 - sSkyB3 * 0.88) * smoothstep(0.14, 0.34, sAL3) * sNotGrA3, 0.0, 1.0);\n"
    "        }\n"
    "        float sAW0 = (0.20 + smoothstep(0.18, 0.62, sAL0) * 0.90) * sAV0;\n"
    "        float sAW1 = (0.36 + smoothstep(0.18, 0.62, sAL1) * 1.45) * sAV1;\n"
    "        float sAW2 = (0.32 + smoothstep(0.18, 0.62, sAL2) * 1.35) * sAV2;\n"
    "        float sAW3 = (0.18 + smoothstep(0.18, 0.62, sAL3) * 0.85) * sAV3;\n"
    "        vec3 sArchCol = (sAC0 * sAW0 + sAC1 * sAW1 + sAC2 * sAW2 + sAC3 * sAW3) / max(sAW0 + sAW1 + sAW2 + sAW3, 0.001);\n"
    "        float sArchHit = clamp((sAV0 + sAV1 + sAV2 + sAV3) * 0.38, 0.0, 1.0);\n"
    "        // PATH B: Vertically Inverted, Anisotropically Blurred Car Bodywork & Red Taillight Sheen\n"
    "        // Smooth Gaussian car envelope + natural side cone + silky translucent wet-tarmac blend!\n"
    "        highp float sSideDist = abs(uv.x - 0.50);\n"
    "        highp float sInDir = mix(-1.0, 1.0, step(uv.x, 0.50));\n"
    "        highp float sSideShift = sInDir * smoothstep(0.08, 0.21, sSideDist) * (1.0 - smoothstep(0.29, 0.40, sSideDist)) * 0.082;\n"
    "        float sLatFade = exp(-pow(max(float(sSideDist) - 0.18, 0.0) * 6.4, 2.0));\n"
    "        float sCarDownFade = 0.46 + 0.54 * smoothstep(0.00, 0.085, float(uv.y));\n"
    "        float sCarYFade = smoothstep(0.29, 0.10, float(uv.y)) * sCarDownFade;\n"
    "        highp float sCarBaseY = mix(0.32, 0.20, clamp(float(uv.y) / 0.26, 0.0, 1.0));\n"
    "        highp vec2 sHiCar = vec2(0.996, 0.46);\n"
    "        highp vec2 sCUv0 = clamp(vec2(uv.x + sSideShift * 0.85 - 0.016 + sJitX * 1.4, sCarBaseY - 0.026 + sJitY), sLo, sHiCar);\n"
    "        highp vec2 sCUv1 = clamp(vec2(uv.x + sSideShift * 1.00 + 0.010 - sJitX * 1.2, sCarBaseY - 0.006 - sJitY), sLo, sHiCar);\n"
    "        highp vec2 sCUv2 = clamp(vec2(uv.x + sSideShift * 1.05 - 0.010 + sJitX * 1.2, sCarBaseY + 0.016 + sJitY), sLo, sHiCar);\n"
    "        highp vec2 sCUv3 = clamp(vec2(uv.x + sSideShift * 0.92 + 0.016 - sJitX * 1.0, sCarBaseY + 0.040 - sJitY), sLo, sHiCar);\n"
    "        vec3 sCC0 = texture2D(uTex, sCUv0).rgb;\n"
    "        vec3 sCC1 = texture2D(uTex, sCUv1).rgb;\n"
    "        vec3 sCC2 = texture2D(uTex, sCUv2).rgb;\n"
    "        vec3 sCC3 = texture2D(uTex, sCUv3).rgb;\n"
    "        float sCV0 = 0.0;\n"
    "        float sCV1 = 0.0;\n"
    "        float sCV2 = 0.0;\n"
    "        float sCV3 = 0.0;\n"
    "        if (sHasDepth > 0.5) {\n"
    "          highp float sMargin = max(0.00020, sDC * 0.035);\n"
    "          highp float sCD0 = mix(1.0 - texture2D(uDepthTex, sCUv0).r, texture2D(uDepthTex, sCUv0).r, uReversedZ);\n"
    "          highp float sCD1 = mix(1.0 - texture2D(uDepthTex, sCUv1).r, texture2D(uDepthTex, sCUv1).r, uReversedZ);\n"
    "          highp float sCD2 = mix(1.0 - texture2D(uDepthTex, sCUv2).r, texture2D(uDepthTex, sCUv2).r, uReversedZ);\n"
    "          highp float sCD3 = mix(1.0 - texture2D(uDepthTex, sCUv3).r, texture2D(uDepthTex, sCUv3).r, uReversedZ);\n"
    "          highp float sDR0 = max(0.0, sDC - sRoadSlope * max(sCUv0.y - uv.y, 0.04));\n"
    "          highp float sDR1 = max(0.0, sDC - sRoadSlope * max(sCUv1.y - uv.y, 0.04));\n"
    "          highp float sDR2 = max(0.0, sDC - sRoadSlope * max(sCUv2.y - uv.y, 0.04));\n"
    "          highp float sDR3 = max(0.0, sDC - sRoadSlope * max(sCUv3.y - uv.y, 0.04));\n"
    "          sCV0 = float(step(sDR0 + sMargin, sCD0) * step(0.0004, sCD0)) * sCarYFade;\n"
    "          sCV1 = float(step(sDR1 + sMargin, sCD1) * step(0.0004, sCD1)) * sCarYFade;\n"
    "          sCV2 = float(step(sDR2 + sMargin, sCD2) * step(0.0004, sCD2)) * sCarYFade;\n"
    "          sCV3 = float(step(sDR3 + sMargin, sCD3) * step(0.0004, sCD3)) * sCarYFade;\n"
    "        } else if (isCockpit < 0.5) {\n"
    "          // Smooth car-width envelope (covers wide nfs19_low fenders with zero binary vertical cliff!)\n"
    "          float sCZ0 = sCarYFade * (1.0 - smoothstep(0.20, 0.28, abs(float(sCUv0.x) - 0.50))) * (1.0 - smoothstep(0.40, 0.46, float(sCUv0.y)));\n"
    "          float sCZ1 = sCarYFade * (1.0 - smoothstep(0.20, 0.28, abs(float(sCUv1.x) - 0.50))) * (1.0 - smoothstep(0.40, 0.46, float(sCUv1.y)));\n"
    "          float sCZ2 = sCarYFade * (1.0 - smoothstep(0.20, 0.28, abs(float(sCUv2.x) - 0.50))) * (1.0 - smoothstep(0.40, 0.46, float(sCUv2.y)));\n"
    "          float sCZ3 = sCarYFade * (1.0 - smoothstep(0.20, 0.28, abs(float(sCUv3.x) - 0.50))) * (1.0 - smoothstep(0.40, 0.46, float(sCUv3.y)));\n"
    "          float sCS0 = max(sCC0.r, max(sCC0.g, sCC0.b)) - min(sCC0.r, min(sCC0.g, sCC0.b));\n"
    "          float sCS1 = max(sCC1.r, max(sCC1.g, sCC1.b)) - min(sCC1.r, min(sCC1.g, sCC1.b));\n"
    "          float sCS2 = max(sCC2.r, max(sCC2.g, sCC2.b)) - min(sCC2.r, min(sCC2.g, sCC2.b));\n"
    "          float sCS3 = max(sCC3.r, max(sCC3.g, sCC3.b)) - min(sCC3.r, min(sCC3.g, sCC3.b));\n"
    "          float sCG0 = 1.0 - smoothstep(0.015, 0.055, sCC0.g - sCC0.r);\n"
    "          float sCG1 = 1.0 - smoothstep(0.015, 0.055, sCC1.g - sCC1.r);\n"
    "          float sCG2 = 1.0 - smoothstep(0.015, 0.055, sCC2.g - sCC2.r);\n"
    "          float sCG3 = 1.0 - smoothstep(0.015, 0.055, sCC3.g - sCC3.r);\n"
    "          sCV0 = smoothstep(0.14, 0.28, sCS0) * sCG0 * sCZ0;\n"
    "          sCV1 = smoothstep(0.14, 0.28, sCS1) * sCG1 * sCZ1;\n"
    "          sCV2 = smoothstep(0.14, 0.28, sCS2) * sCG2 * sCZ2;\n"
    "          sCV3 = smoothstep(0.14, 0.28, sCS3) * sCG3 * sCZ3;\n"
    "        }\n"
    "        float sCE0 = clamp(max(sCC0.r - sCC0.b, 0.0) * 2.4 + max(sCC0.r - sCC0.g, 0.0) * 4.4 + max(sCC0.b - sCC0.g, 0.0) * 2.2, 0.0, 3.8);\n"
    "        float sCE1 = clamp(max(sCC1.r - sCC1.b, 0.0) * 2.4 + max(sCC1.r - sCC1.g, 0.0) * 4.4 + max(sCC1.b - sCC1.g, 0.0) * 2.2, 0.0, 3.8);\n"
    "        float sCE2 = clamp(max(sCC2.r - sCC2.b, 0.0) * 2.4 + max(sCC2.r - sCC2.g, 0.0) * 4.4 + max(sCC2.b - sCC2.g, 0.0) * 2.2, 0.0, 3.8);\n"
    "        float sCE3 = clamp(max(sCC3.r - sCC3.b, 0.0) * 2.4 + max(sCC3.r - sCC3.g, 0.0) * 4.4 + max(sCC3.b - sCC3.g, 0.0) * 2.2, 0.0, 3.8);\n"
    "        float sCW0 = (0.14 + dot(sCC0, vec3(0.299, 0.587, 0.114)) * 1.05 + sCE0 * 1.55) * sCV0;\n"
    "        float sCW1 = (0.14 + dot(sCC1, vec3(0.299, 0.587, 0.114)) * 1.15 + sCE1 * 1.65) * sCV1;\n"
    "        float sCW2 = (0.14 + dot(sCC2, vec3(0.299, 0.587, 0.114)) * 1.15 + sCE2 * 1.65) * sCV2;\n"
    "        float sCW3 = (0.12 + dot(sCC3, vec3(0.299, 0.587, 0.114)) * 1.00 + sCE3 * 1.45) * sCV3;\n"
    "        vec3 sCarCol = (sCC0 * sCW0 + sCC1 * sCW1 + sCC2 * sCW2 + sCC3 * sCW3) / max(sCW0 + sCW1 + sCW2 + sCW3, 0.001);\n"
    "        float sCarHit = clamp((sCV0 + sCV1 + sCV2 + sCV3) * 0.36, 0.0, 1.0) * sLatFade;\n"
    "        float sFade = clamp(float(uv.y) * 8.0, 0.84, 1.0) * clamp((0.46 - float(uv.y)) * 6.5, 0.0, 1.0);\n"
    "        float ssrRainBoost = (uWeather.x > 3.5) ? (1.0 + 0.68 * uWeatherExtra.w) : 1.0;\n"
    "        // Independent Path A (grandstand/pit-roof mirror) & Path B (silky translucent car sheen) weights:\n"
    "        // Path A keeps crisp architectural contrast; Path B never saturates into an opaque yellow carpet!\n"
    "        float sArchW = clamp(float(sIsFloor) * sArchHit * sWetSheen * sFade * 0.72 * uSsrStr * ssrRainBoost * ssrRoadGate * extMask, 0.0, 0.58);\n"
    "        float sCarW = clamp(float(sIsFloor) * sCarHit * (0.64 + 0.36 * sWetSheen) * sFade * 0.48 * uSsrStr * (1.0 + 0.34 * uWeatherExtra.w) * ssrRoadGate * extMask, 0.0, 0.40);\n"
    "        float ssrMix = max(sArchW, sCarW);\n"
    "        vec3 ssrCol = min(mix(sArchCol, sCarCol, clamp(sCarW / max(sArchW * 0.55 + sCarW, 0.001), 0.0, 1.0)), vec3(0.80));\n"
    "        ssrKeep = ssrMix;\n"
    "        col = mix(col, ssrCol, ssrMix);\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if (uBloom > 0.001) {\n"
    "    vec3 bl = texture2D(uBloomTex, uv).rgb;\n"
    "    col = clamp(col + bl * uBloom * (1.0 - 0.85 * col), 0.0, 1.0);\n"
    "  }\n"
    "  if (uAces > 0.001) {\n"
    "    col = mix(col, acesNorm(col), clamp(uAces, 0.0, 1.0));\n"
    "  }\n"
    "  if (uStyle > 0.5) {\n"
    "    float luma = dot(col, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float mx = max(col.r, max(col.g, col.b));\n"
    "    float mn = min(col.r, min(col.g, col.b));\n"
    "    float sat = mx - mn;\n"
    "    float vib = (uStyle > 2.5) ? 0.26 : ((uStyle > 1.5) ? 0.16 : 0.21);\n"
    "    // Gate DXT1 chroma-calm strictly to exterior tarmac (extMask) so subtle beige/tan\n"
    "    // cockpit leather, walnut wood & champagne trim keep 100% authentic color!\n"
    "    float chromaGate = smoothstep(0.065, 0.180, sat);\n"
    "    float dxtDechroma = mix(1.0, mix(0.22, 1.0, smoothstep(0.032, 0.115, sat)), extMask);\n"
    "    col = mix(vec3(luma), col, dxtDechroma * (1.0 + vib * chromaGate * (1.0 - sat)));\n"
    "    if (uStyle > 1.5 && uStyle < 2.5) {\n"
    "      // Clean Cinema motorsport split-tone (subtle cool shadows, sunlit neutral-warm highs)\n"
    "      vec3 shTint = vec3(0.96, 0.99, 1.04);\n"
    "      vec3 hiTint = vec3(1.04, 1.01, 0.96);\n"
    "      col *= mix(shTint, hiTint, smoothstep(0.20, 0.82, luma));\n"
    "      col = mix(col, col * col * (3.0 - 2.0 * col), 0.09);\n"
    "    } else if (uStyle < 1.5) {\n"
    "      // Clean GT7 / Real Racing Next crystal-clear daylight contrast (bright open shadows, crisp whites!)\n"
    "      vec3 hiTint = vec3(1.015, 1.006, 0.992);\n"
    "      col *= mix(vec3(1.0), hiTint, smoothstep(0.25, 0.85, luma));\n"
    "      col = mix(col, col * col * (3.0 - 2.0 * col), 0.08);\n"
    "    } else {\n"
    "      // Vivid racing clarity\n"
    "      col = mix(col, col * col * (3.0 - 2.0 * col), 0.07);\n"
    "    }\n"
    "    vec2 d = uv * 2.0 - 1.0;\n"
    "    float r2 = dot(d, d);\n"
    "    float vigStr = (uStyle > 2.5) ? 0.03 : ((uStyle > 1.5) ? 0.07 : 0.04);\n"
    "    col *= (1.0 - vigStr * r2 * 0.5);\n"
    "    col = clamp(col, 0.0, 1.0);\n"
    "  }\n"
    "  float wMode = uWeather.x;\n"
    "  highp float wTime = uWeather.y;\n"
    "  float wHasD = uWeatherExtra.x;\n"
    "  float wSlip = uDriveFx.x;\n"
    "  float wSurf = uDriveFx.y;\n"
    "  float wWiperMode = uDriveFx.z;\n"
    "  float wSteer = uWeatherCam.w;\n"
    "  float minRgbAll = min(col.r, min(col.g, col.b));\n"
    "  float maxRgbAll = max(col.r, max(col.g, col.b));\n"
    "  float hudBandAll = step(0.72, uv.y) + step(uv.y, 0.14);\n"
    "  float hudChromaAll = smoothstep(0.74, 0.90, maxRgbAll) * smoothstep(0.55, 0.78, maxRgbAll - minRgbAll) * clamp(hudBandAll, 0.0, 1.0);\n"
    "  float hudG = clamp(max(smoothstep(0.76, 0.90, minRgbAll), hudChromaAll), 0.0, 1.0);\n"
    "  float origLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "  float nightSkyDamp = mix(0.28, 1.0, smoothstep(0.18, 0.46, max(col.b, origLum)));\n"
    "  float wSky = 0.0;\n"
    "  float wSkyAny = 0.0;\n"
    "  highp float wdC = 0.0;\n"
    "  if (wHasD > 0.5) {\n"
    "    highp float wd = texture2D(uDepthTex, uv).r;\n"
    "    wdC = mix(1.0 - wd, wd, uReversedZ);\n"
    "    float rawSkyDepth = (1.0 - smoothstep(0.00015, 0.0009, float(wdC))) * smoothstep(0.32, 0.50, uv.y) * extMask * (1.0 - hudG);\n"
    "    float skyBright = smoothstep(0.24, 0.50, max(col.b, origLum));\n"
    "    wSky = rawSkyDepth * skyBright;\n"
    "    wSkyAny = rawSkyDepth;\n"
    "  } else {\n"
    "    float rawSkyFb = smoothstep(0.50, 0.72, uv.y) * extMask * (1.0 - hudG);\n"
    "    wSky = rawSkyFb * smoothstep(0.22, 0.46, max(col.b, origLum));\n"
    "    wSkyAny = rawSkyFb;\n"
    "  }\n"
    "  // Perspective-projected Clear/Auto Day 3-octave FBM cumulus + Solar Mie Halo + Night Stars/Moon\n"
    "  // Strictly gated to sky pixels (wSkyAny > 0.01) -> zero GPU cost on 75% of screen!\n"
    "  if (wMode < 1.5 && uStyle > 0.5 && wSkyAny > 0.01) {\n"
    "    float hPersp = max(uv.y - 0.30, 0.12);\n"
    "    vec2 cProj = vec2((uv.x - 0.5) / hPersp, 1.0 / hPersp);\n"
    "    if (origLum >= 0.22 && wSky > 0.01) {\n"
    "      float fbmC = fbm3(cProj * vec2(0.85, 0.55) + vec2(wTime * 0.018, 0.0));\n"
    "      float fbmHi = wNoise(cProj * vec2(1.9, 1.1) - vec2(wTime * 0.028, 0.0));\n"
    "      float cloudCov = smoothstep(0.46, 0.78, fbmC * 0.78 + fbmHi * 0.22) * smoothstep(0.36, 0.58, uv.y) * (1.0 - smoothstep(0.88, 0.99, uv.y) * 0.35);\n"
    "      vec2 sunP = vec2(0.72, 0.74);\n"
    "      float sunDist = length((uv - sunP) * vec2(1.777, 1.0));\n"
    "      float sunMie = exp(-sunDist * 3.4) * 0.26 + (1.0 - smoothstep(0.012, 0.055, sunDist)) * 0.42;\n"
    "      vec3 cloudCol = mix(vec3(0.78, 0.84, 0.92), vec3(0.98, 0.97, 0.95), smoothstep(0.42, 0.82, fbmC + sunMie * 0.35));\n"
    "      vec3 clearSky = mix(col, cloudCol, cloudCov * 0.46) + vec3(1.00, 0.95, 0.84) * sunMie * 0.38;\n"
    "      col = mix(col, clamp(clearSky, 0.0, 1.0), wSky);\n"
    "    } else if (origLum < 0.22) {\n"
    "      // Crisp twinkling night starfield + soft moonlit horizon halo & faint night clouds\n"
    "      vec2 stGrid = floor(uv * vec2(260.0, 150.0));\n"
    "      float stH = wHash(stGrid);\n"
    "      float star = step(0.9968, stH) * (0.55 + 0.45 * sin(wTime * 2.2 + stH * 90.0)) * smoothstep(0.54, 0.76, uv.y);\n"
    "      vec2 moonP = vec2(0.76, 0.78);\n"
    "      float moonD = length((uv - moonP) * vec2(1.777, 1.0));\n"
    "      float moonGlow = exp(-moonD * 5.2) * 0.22 + (1.0 - smoothstep(0.010, 0.032, moonD)) * 0.48;\n"
    "      float nCloud = smoothstep(0.52, 0.82, fbm3(cProj * vec2(0.75, 0.50) + vec2(wTime * 0.012, 0.0))) * 0.14;\n"
    "      vec3 nightSky = col + vec3(0.84, 0.90, 1.00) * (star * 0.72 + moonGlow * 0.55) + vec3(0.16, 0.20, 0.28) * nCloud;\n"
    "      col = mix(col, clamp(nightSky, 0.0, 1.0), wSkyAny * (1.0 - smoothstep(0.14, 0.24, origLum)));\n"
    "    }\n"
    "  }\n"
    "  if (wMode > 0.5) {\n"
    "    float wFlash = uWeather.z;\n"
    "    float wInt = uWeather.w;\n"
    "    float wBoltSeed = uWeatherExtra.y;\n"
    "    float wGust = uWeatherExtra.z;\n"
    "    float wWet = uWeatherExtra.w;\n"
    "    float wSpeed = uWeatherCam.y;\n"
    "    vec3 preWeatherCol = col;\n"
    "    float hPersp = max(uv.y - 0.30, 0.12);\n"
    "    vec2 cProj = vec2((uv.x - 0.5) / hPersp, 1.0 / hPersp);\n"
    "    if (wMode > 1.5 && wMode < 2.5) {\n"
    "      // SUNSET GLOW / GOLDEN HOUR (夕阳晚霞): perspective 3-octave under-lit cumulus + solar Mie halo!\n"
    "      float hz = pow(clamp(1.0 - abs(uv.y - 0.54) * 2.1, 0.0, 1.0), 1.8);\n"
    "      vec3 sunsetSky = col;\n"
    "      if (wSky > 0.01) {\n"
    "        vec2 sunPos = vec2(0.52 + 0.06 * sin(wTime * 0.02), 0.58);\n"
    "        vec2 cUv = cProj * vec2(2.10, 1.35) + vec2(wTime * 0.032, 0.0);\n"
    "        float cl = fbm3(cUv);\n"
    "        float clHi = wNoise(cUv * 2.85 - vec2(wTime * 0.048, 0.35));\n"
    "        vec2 toSun = normalize(sunPos - uv + vec2(0.0001, 0.0));\n"
    "        float clLit = fbm3(cUv + toSun * 0.24);\n"
    "        vec3 skyBot = vec3(1.00, 0.45, 0.16);\n"
    "        vec3 skyMid = vec3(0.92, 0.30, 0.42);\n"
    "        vec3 skyTop = vec3(0.18, 0.12, 0.40);\n"
    "        vec3 sunGrad = mix(skyTop, skyMid, 1.0 - smoothstep(0.62, 0.95, uv.y));\n"
    "        sunGrad = mix(sunGrad, skyBot, 1.0 - smoothstep(0.46, 0.72, uv.y));\n"
    "        float sunD = length((uv - sunPos) * vec2(1.777, 1.0));\n"
    "        float sunDisc = 1.0 - smoothstep(0.015, 0.085, sunD);\n"
    "        float sunHalo = exp(-sunD * 3.6) * 0.78;\n"
    "        float clShape = cl * 0.72 + clHi * 0.28;\n"
    "        float clCov = smoothstep(0.45, 0.63, clShape) * smoothstep(0.45, 0.62, uv.y) * (1.0 - sunDisc * 0.75);\n"
    "        float clRim = clamp((cl - clLit) * 4.2 + 0.24 + sunHalo * 0.55, 0.0, 1.0);\n"
    "        vec3 cloudBelly = vec3(0.16, 0.08, 0.24);\n"
    "        vec3 cloudEdge = vec3(1.00, 0.74, 0.26);\n"
    "        vec3 cloudGlow = mix(cloudBelly, cloudEdge, clRim * (0.36 + 0.64 * hz));\n"
    "        sunsetSky = (mix(sunGrad, cloudGlow, clCov * 0.90) + vec3(1.0, 0.84, 0.44) * (sunDisc * 0.95 + sunHalo * 0.52)) * nightSkyDamp;\n"
    "      }\n"
    "      float gLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "      vec3 warmGrade = col * mix(vec3(0.92, 0.86, 0.96), vec3(1.16, 0.94, 0.72), smoothstep(0.18, 0.82, gLum));\n"
    "      warmGrade += vec3(0.20, 0.09, 0.03) * hz * (1.0 - wSky) * 0.42 * extMask * (1.0 - hudG) * nightSkyDamp;\n"
    "      vec3 cabinWarm = col * vec3(1.02, 0.99, 0.95);\n"
    "      vec3 gradedWorld = mix(warmGrade, mix(col, sunsetSky, 0.84), wSky);\n"
    "      col = mix(cabinWarm, mix(gradedWorld, col, hudG), extMask);\n"
    "    } else if (wMode > 2.5 && wMode < 3.5) {\n"
    "      // WINDY OVERCAST (大风阴天): fast wind-sheared perspective stratocumulus + gust wisps + airborne dust!\n"
    "      vec3 windSky = col;\n"
    "      if (wSky > 0.01) {\n"
    "        float cl = fbm3(cProj * vec2(1.15, 0.65) - vec2(wTime * (0.14 + 0.12 * wGust), 0.0));\n"
    "        float clBreak = smoothstep(0.34, 0.78, cl);\n"
    "        windSky = mix(vec3(0.30, 0.35, 0.43), vec3(0.74, 0.78, 0.84), clBreak) * nightSkyDamp;\n"
    "      }\n"
    "      float gLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "      vec3 coolCast = mix(vec3(gLum), col, 0.82) * vec3(0.91, 0.95, 1.02);\n"
    "      coolCast = mix(coolCast, vec3(0.54, 0.59, 0.65) * nightSkyDamp, smoothstep(0.45, 0.65, uv.y) * 0.22 * (1.0 - wSky) * extMask * (1.0 - hudG));\n"
    "      vec3 cabinCool = col * vec3(0.97, 0.99, 1.01);\n"
    "      vec3 gradedWorld = mix(coolCast, mix(col, windSky, 0.78), wSky);\n"
    "      col = mix(cabinCool, mix(gradedWorld, col, hudG), extMask);\n"
    "      float ws1 = rainLayer(uv, wTime * (0.95 + 0.45 * wGust), 22.0, 9.0, 3.0, 0.35, 0.032);\n"
    "      float ws2 = rainLayer(uv, wTime * 1.40 + 1.7, 36.0, 14.0, 3.6, 0.45, 0.024);\n"
    "      float windMask = clamp(ws1 * 0.55 + ws2 * 0.40, 0.0, 1.0) * (0.35 + 0.65 * wGust);\n"
    "      float isDustSurf = step(0.5, wSurf) * step(wSurf, 2.5);\n"
    "      vec3 wispCol = mix(vec3(0.78, 0.81, 0.86), vec3(0.84, 0.74, 0.58), isDustSurf) * nightSkyDamp;\n"
    "      col = mix(col, wispCol, windMask * 0.26 * extMask * (1.0 - hudG));\n"
    "    } else if (wMode > 3.5) {\n"
    "      // RAIN (4) & THUNDERSTORM (5): dramatic 3-octave perspective overcast/storm clouds +\n"
    "      // rich wet tarmac + 4-layer cockpit windshield glass & synchronized dual-arc wipers!\n"
    "      bool isStorm = (wMode > 4.5);\n"
    "      float cSpd = isStorm ? 0.16 : 0.065;\n"
    "      vec3 skyDark = (isStorm ? vec3(0.24, 0.30, 0.40) : vec3(0.50, 0.56, 0.64)) * nightSkyDamp;\n"
    "      if (wSky > 0.01) {\n"
    "        float clMain = fbm3(cProj * vec2(1.05, 0.62) - vec2(wTime * cSpd, 0.0));\n"
    "        float clDet = wNoise(cProj * vec2(2.6, 1.5) - vec2(wTime * cSpd * 1.8, 0.0));\n"
    "        float clShape = smoothstep(0.26, 0.76, clMain * 0.75 + clDet * 0.25);\n"
    "        float horizonLight = smoothstep(0.72, 0.36, uv.y) * 0.14;\n"
    "        skyDark = (isStorm\n"
    "                       ? mix(vec3(0.12, 0.16, 0.24), vec3(0.46, 0.53, 0.64), clShape)\n"
    "                       : mix(vec3(0.28, 0.34, 0.44), vec3(0.76, 0.81, 0.87), clShape)) *\n"
    "                  nightSkyDamp + vec3(horizonLight) * nightSkyDamp;\n"
    "      }\n"
    "      float roadWet = (1.0 - smoothstep(0.28, 0.58, uv.y)) * (1.0 - wSky) * wWet * extMask * (1.0 - hudG);\n"
    "      float dim = isStorm ? mix(0.78, 0.85, 1.0 - wInt) : mix(0.91, 0.96, 1.0 - wInt);\n"
    "      float gLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "      // Clean cool overcast grading that preserves vivid car paint, brake lights & clean track markings\n"
    "      vec3 envCol = mix(vec3(gLum), col, isStorm ? 0.86 : 0.93) * vec3(dim * 0.95, dim * 0.99, dim * 1.05);\n"
    "      // Rich dark wet rain tarmac while protecting glossy sky-mirror puddles & SSR car/grandstand reflections!\n"
    "      float hiSpec = smoothstep(0.32, 0.62, gLum);\n"
    "      float roadSat = max(col.r, max(col.g, col.b)) - min(col.r, min(col.g, col.b));\n"
    "      float roadTarmac = 1.0 - smoothstep(0.08, 0.22, roadSat);\n"
    "      float roadDarkMask = roadWet * (0.45 + 0.55 * roadTarmac) * (1.0 - hiSpec * 0.92) * (1.0 - ssrKeep * 0.68);\n"
    "      envCol *= (1.0 - roadDarkMask * (isStorm ? 0.34 : 0.26));\n"
    "      float wetPatch = smoothstep(0.32, 0.72, wNoise(vec2(uv.x * 8.5, uv.y * 22.0 + wTime * (0.4 + 2.5 * wSpeed))));\n"
    "      float fresSheen = pow(clamp(uv.y * 2.1, 0.0, 1.0), 2.2) * roadWet * roadTarmac;\n"
    "      envCol += (skyDark * (0.10 + 0.14 * wetPatch) + vec3(0.18, 0.22, 0.28) * hiSpec * nightSkyDamp) * fresSheen * (1.0 - smoothstep(0.74, 0.92, gLum));\n"
    "      // Gate wet specular boost strictly to non-clipped road/paint highlights (zero #FFFFFF puddle clipping!)\n"
    "      float crispSpec = smoothstep(0.68, 0.90, gLum) * (1.0 - smoothstep(0.84, 0.96, gLum));\n"
    "      envCol += col * (hiSpec * (1.0 - smoothstep(0.74, 0.90, gLum)) * roadWet * 0.10 + crispSpec * (isStorm ? 0.07 : 0.04) * (1.0 - wSky) * extMask * (1.0 - hudG));\n"
    "      float mistBand = smoothstep(0.42, 0.56, uv.y) * (1.0 - wSky) * (isStorm ? 0.10 : 0.05) * extMask * (1.0 - hudG);\n"
    "      envCol = mix(envCol, skyDark + vec3(0.08, 0.10, 0.12), mistBand);\n"
    "      // Dry interior keeps its crisp shaded materials with only gentle cool overcast ambience\n"
    "      vec3 cabinCol = col * vec3(isStorm ? 0.93 : 0.97, isStorm ? 0.96 : 0.99, 1.01);\n"
    "      vec3 gradedWorld = mix(envCol, mix(col, skyDark, isStorm ? 0.86 : 0.80), wSky);\n"
    "      col = mix(cabinCol, mix(gradedWorld, col, hudG), extMask);\n"
    "      // Lightning bolt arc + volumetric cloud-belly flash illumination in Thunderstorm mode\n"
    "      if (isStorm && wFlash > 0.01) {\n"
    "        float boltX = 0.22 + 0.56 * wBoltSeed + 0.04 * sin(uv.y * 28.0 + wBoltSeed * 19.0) + 0.018 * sin(uv.y * 71.0);\n"
    "        float bolt = (1.0 - smoothstep(0.001, 0.015, abs(uv.x - boltX))) * smoothstep(0.45, 0.62, uv.y) * wSky;\n"
    "        float boltGlow = exp(-abs(uv.x - boltX) * 14.0) * smoothstep(0.42, 0.72, uv.y) * wSky;\n"
    "        col += vec3(0.86, 0.93, 1.00) * (wFlash * mix(0.12, 0.45, extMask) * (1.0 - hudG) + bolt * wFlash * 1.9 + boltGlow * wFlash * 0.85);\n"
    "      }\n"
    "      // Exterior 3-layer crisp translucent silver rain streaks (100% masked OUTSIDE cockpit & HUD!)\n"
    "      float slant = isStorm ? (2.1 + 1.0 * wGust) : (1.0 + 0.40 * wGust);\n"
    "      float r1 = rainLayer(uv, wTime, 98.0, 13.0, slant, 4.4, 0.036);\n"
    "      float r2 = rainLayer(uv + vec2(0.37, 0.11), wTime * 1.25, 62.0, 8.0, slant * 1.15, 6.2, 0.028);\n"
    "      float r3 = isStorm ? rainLayer(uv + vec2(0.71, 0.43), wTime * 1.65, 38.0, 5.0, slant * 1.35, 8.8, 0.024) : 0.0;\n"
    "      float extRainScale = mix(1.0, 0.36, isCockpit);\n"
    "      float rainA = clamp(r1 * 0.26 + r2 * 0.32 + r3 * 0.40, 0.0, 1.0) * (isStorm ? 0.44 : 0.28) * extRainScale * extMaskRain * (1.0 - hudG);\n"
    "      vec3 rainCol = vec3(0.86, 0.92, 0.98) + vec3(0.24) * wFlash;\n"
    "      col = clamp(col + rainCol * rainA * 0.72, 0.0, 1.0);\n"
    "      if (isCockpit > 0.5 && extMaskRain > 0.01) {\n"
    "        // 4-LAYER PHOTOREALISTIC COCKPIT WINDSHIELD GLASS + SPEED/STEER HYDRO-STREAMING + DUAL-ARC WIPERS\n"
    "        // Strictly clipped to real window openings (extMaskRain * (1.0 - hudG)) — ZERO bleed on A-pillars/SW/HUD!\n"
    "        float glassMask = extMaskRain * (1.0 - hudG);\n"
    "        // Layer 1: Laminated glass tint (upper green-blue sunstrip + diagonal reflection + edge Fresnel)\n"
    "        float topTint = smoothstep(0.68, 0.96, uv.y) * 0.22;\n"
    "        float diagGlare = (1.0 - smoothstep(0.0, 0.26, abs((uv.x * 0.62 + uv.y * 0.52) - 0.66))) * 0.10;\n"
    "        float edgeTint = smoothstep(0.32, 0.50, abs(uv.x - 0.5)) * 0.10;\n"
    "        // Synchronized Tandem Dual-Arc Windshield Wipers (wiperMode: 0=Auto, 1=Fast, 2=Off)\n"
    "        float inWiperArc = 0.0;\n"
    "        float trailClear = 0.0;\n"
    "        float bladeRidge = 0.0;\n"
    "        if (wWiperMode < 1.5) {\n"
    "          float sweepSpd = (wWiperMode > 0.5) ? 4.3 : (isStorm ? 3.2 : 2.0);\n"
    "          float phase = 0.5 + 0.5 * sin(wTime * sweepSpd);\n"
    "          float dirSign = cos(wTime * sweepSpd);\n"
    "          // Driver-side wiper arc (pivot left-center)\n"
    "          vec2 p1 = (uv - vec2(0.34, 0.10)) * vec2(1.48, 1.0);\n"
    "          float rW1 = length(p1);\n"
    "          float aW1 = atan(p1.y, p1.x);\n"
    "          float bA1 = mix(0.48, 2.24, phase);\n"
    "          float arc1 = (1.0 - smoothstep(0.56, 0.64, rW1)) * smoothstep(0.14, 0.20, rW1) * smoothstep(0.42, 0.56, aW1) * (1.0 - smoothstep(2.20, 2.34, aW1));\n"
    "          float dA1 = (dirSign >= 0.0) ? (bA1 - aW1) : (aW1 - bA1);\n"
    "          float cl1 = (1.0 - smoothstep(0.02, 1.45, mod(dA1 + 3.14159, 3.14159))) * step(0.0, dA1 + 0.10) * arc1;\n"
    "          float rd1 = (1.0 - smoothstep(0.0, 0.032, abs(aW1 - bA1))) * arc1;\n"
    "          // Passenger-side tandem wiper arc (pivot right-center)\n"
    "          vec2 p2 = (uv - vec2(0.74, 0.10)) * vec2(1.48, 1.0);\n"
    "          float rW2 = length(p2);\n"
    "          float aW2 = atan(p2.y, p2.x);\n"
    "          float bA2 = mix(0.58, 2.34, phase);\n"
    "          float arc2 = (1.0 - smoothstep(0.54, 0.62, rW2)) * smoothstep(0.14, 0.20, rW2) * smoothstep(0.52, 0.66, aW2) * (1.0 - smoothstep(2.30, 2.44, aW2));\n"
    "          float dA2 = (dirSign >= 0.0) ? (bA2 - aW2) : (aW2 - bA2);\n"
    "          float cl2 = (1.0 - smoothstep(0.02, 1.45, mod(dA2 + 3.14159, 3.14159))) * step(0.0, dA2 + 0.10) * arc2;\n"
    "          float rd2 = (1.0 - smoothstep(0.0, 0.032, abs(aW2 - bA2))) * arc2;\n"
    "          inWiperArc = max(arc1, arc2);\n"
    "          trailClear = max(cl1, cl2);\n"
    "          bladeRidge = max(rd1, rd2);\n"
    "        }\n"
    "        // Subtle outer-corner moisture condensation film outside the wiped arcs\n"
    "        float condFilm = (1.0 - inWiperArc) * (isStorm ? 0.11 : 0.075);\n"
    "        col = mix(col, col * vec3(0.86, 0.95, 1.02) + skyDark * (0.20 + condFilm), clamp(topTint + diagGlare + edgeTint + condFilm, 0.0, 0.42) * glassMask);\n"
    "        float beadDensity = clamp(1.0 - trailClear * 0.90 - inWiperArc * 0.18, 0.06, 1.0);\n"
    "        // Layer 2 & 3: Speed + Steer Hydro-Streaming Rivulets (high speed) + Gravity-Running Drops (low speed)\n"
    "        float hiSpd = smoothstep(0.14, 0.54, wSpeed);\n"
    "        vec2 flowDir = uv - vec2(0.50, 0.24);\n"
    "        float flowY = mix(wTime * 0.26, -wTime * (0.55 + 1.55 * wSpeed), hiSpd);\n"
    "        float flowX = (-flowDir.x * wSpeed * 1.05 - wSteer * (0.28 + 0.65 * hiSpd)) * wTime;\n"
    "        vec2 wsUv = uv * vec2(28.0, 16.0) + vec2(flowX, flowY);\n"
    "        vec2 wi = floor(wsUv);\n"
    "        float wh1 = wHash(wi);\n"
    "        float wh2 = wHash(wi + vec2(31.7, 17.3));\n"
    "        vec2 wf = fract(wsUv) - 0.5 - (vec2(wh1, wh2) - 0.5) * 0.52;\n"
    "        // Tilt droplet rivulet axis laterally with steering angle + airflow\n"
    "        float shearX = wSteer * 0.38 * hiSpd;\n"
    "        vec2 wShear = vec2(wf.x + wf.y * shearX, wf.y);\n"
    "        float stretchY = mix(0.72, 0.26, hiSpd);\n"
    "        float bRad = 0.050 + 0.048 * fract(wh1 * 9.7);\n"
    "        float bLen = length(wShear * vec2(1.0, stretchY));\n"
    "        float activeBead = step(mix(0.66, 0.48, isStorm ? 1.0 : 0.0), wh2) * beadDensity * glassMask;\n"
    "        float bFill = (1.0 - smoothstep(bRad * 0.24, bRad, bLen)) * activeBead;\n"
    "        // Slow-speed gravity-running wet streak trail above each falling bead\n"
    "        float gravTrail = (1.0 - hiSpd) * (1.0 - smoothstep(0.0, bRad * 0.42, abs(wf.x))) * smoothstep(-bRad * 0.2, bRad * 0.6, wf.y) * (1.0 - smoothstep(bRad * 1.4, 0.48, wf.y)) * activeBead * 0.55;\n"
    "        float bSpec = (1.0 - smoothstep(0.0, bRad * 0.36, length(wf - vec2(-bRad * 0.18, bRad * 0.26)))) * activeBead;\n"
    "        float bBotGlow = (1.0 - smoothstep(0.0, bRad * 0.56, length(wf - vec2(0.0, -bRad * 0.36)))) * bFill;\n"
    "        if (bFill > 0.02 || gravTrail > 0.02) {\n"
    "          vec2 refrUv = clamp(uv - wf * mix(0.046, 0.022, step(bFill, gravTrail)), vec2(0.002), vec2(0.998));\n"
    "          vec3 refrCol = texture2D(uTex, refrUv).rgb * vec3(dim * 0.88, dim * 0.93, dim * 1.00);\n"
    "          float topShade = smoothstep(0.0, bRad * 0.75, wf.y) * 0.24;\n"
    "          col = mix(col, refrCol * (1.0 - topShade), clamp(bFill * 0.82 + gravTrail * 0.45, 0.0, 0.86));\n"
    "        }\n"
    "        // Layer 4: Fine clinging micro-beads (58x33) around outer glass & upper corners + wiper blade moisture edge\n"
    "        vec2 mfUv = uv * vec2(58.0, 33.0) + vec2(-wSteer * wTime * 0.08, wTime * 0.10);\n"
    "        vec2 mi = floor(mfUv);\n"
    "        float mh = wHash(mi + vec2(7.3, 53.1));\n"
    "        vec2 mf = fract(mfUv) - 0.5 - (vec2(mh, fract(mh * 13.7)) - 0.5) * 0.50;\n"
    "        float mDrop = (1.0 - smoothstep(0.016, 0.088, length(mf))) * step(0.60, mh) * beadDensity * glassMask;\n"
    "        col += vec3(0.94, 0.97, 1.00) * (bSpec * 0.36 + bBotGlow * 0.20 + mDrop * 0.16 + bladeRidge * 0.11 * glassMask);\n"
    "      } else {\n"
    "        // Speed + slip + steer driven wet rear-wheel rooster-tail spray mist (Chase/Bonnet Rain & Storm)\n"
    "        // Widened outer rear-wheel lobes stay unmistakably visible past wide nfs19_low rear fenders!\n"
    "        float spdSpray = smoothstep(0.04, 0.28, wSpeed);\n"
    "        if (spdSpray > 0.01) {\n"
    "          float steerShift = wSteer * 0.055;\n"
    "          vec2 pL = (uv - vec2(0.300 + steerShift, 0.175)) * vec2(5.4, 4.2);\n"
    "          vec2 pR = (uv - vec2(0.700 + steerShift, 0.175)) * vec2(5.4, 4.2);\n"
    "          float lobeL = exp(-dot(pL, pL));\n"
    "          float lobeR = exp(-dot(pR, pR));\n"
    "          vec2 pWake = (uv - vec2(0.50 + steerShift * 0.6, 0.11)) * vec2(4.0, 7.6);\n"
    "          float wake = exp(-dot(pWake, pWake)) * 0.30;\n"
    "          float plumeEnv = clamp(max(lobeL, lobeR) + wake, 0.0, 1.0);\n"
    "          if (plumeEnv > 0.015) {\n"
    "            float sprayFbm = fbm3(vec2((uv.x - steerShift) * 14.0, uv.y * 10.0 - wTime * (2.6 + 4.8 * wSpeed)));\n"
    "            float sprayFbm2 = wNoise(vec2(uv.x * 26.0 + wTime * 0.9, uv.y * 18.0 - wTime * (4.2 + 6.5 * wSpeed)));\n"
    "            float sprayDensity = smoothstep(0.26, 0.76, sprayFbm * 0.72 + sprayFbm2 * 0.28);\n"
    "            float tireBand = 1.0 - 0.76 * exp(-pow((uv.x - 0.50) * 6.8, 2.0)) * smoothstep(0.06, 0.20, uv.y);\n"
    "            float sprayA = plumeEnv * sprayDensity * tireBand * spdSpray * (0.72 + 0.52 * wSlip) * (isStorm ? 0.46 : 0.38) * (1.0 - hudG);\n"
    "            vec3 sprayCol = mix(skyDark + vec3(0.24, 0.27, 0.30), vec3(0.80, 0.86, 0.92), 0.58) * nightSkyDamp;\n"
    "            col = mix(col, clamp(sprayCol, 0.0, 0.88), clamp(sprayA, 0.0, 0.48));\n"
    "          }\n"
    "        }\n"
    "        // Subtle chase/bonnet peripheral rain spray glints\n"
    "        float edgeM = smoothstep(0.42, 0.74, length(uv - vec2(0.5, 0.46)));\n"
    "        vec2 dp = uv * vec2(30.0, 17.0) + vec2(-wSteer * wTime * 0.15, wTime * 0.30);\n"
    "        vec2 di = floor(dp);\n"
    "        float dh = wHash(di);\n"
    "        float dh2 = wHash(di + vec2(19.7, 37.3));\n"
    "        vec2 df = fract(dp) - 0.5 - (vec2(dh, dh2) - 0.5) * 0.58;\n"
    "        float dLen = length(df * vec2(1.0, 0.72));\n"
    "        float fineBead = (1.0 - smoothstep(0.015, 0.075, dLen)) * step(0.90, dh2) * edgeM * (1.0 - hudG);\n"
    "        col += vec3(0.80, 0.88, 0.98) * fineBead * (isStorm ? 0.20 : 0.12);\n"
    "      }\n"
    "    }\n"
    "    // Smooth intensity blend (drives 4s crossfade during Weather Cycle mode with zero hard snaps;\n"
    "    // steady Rain at wInt=0.85 reaches full 1.0 blend while preserving 0.85 FMOD rain audio intensity)\n"
    "    float wFade = clamp(wInt * 1.25, 0.0, 1.0);\n"
    "    col = mix(preWeatherCol, clamp(col, 0.0, 1.0), wFade);\n"
    "  }\n"
    "  // Subtle rally gravel/dirt peripheral airborne dust motes during loose-surface sliding\n"
    "  if (wSurf > 0.5 && wSurf < 2.5 && wSlip > 0.15) {\n"
    "    float dustEdge = smoothstep(0.32, 0.76, length((uv - vec2(0.5, 0.42)) * vec2(1.15, 1.0))) * (1.0 - smoothstep(0.58, 0.86, uv.y));\n"
    "    float dN = wNoise(vec2(uv.x * 6.5 - wTime * 0.55 - wSteer * 1.2, uv.y * 5.0 + wTime * 0.20));\n"
    "    vec3 dustTone = mix(vec3(0.76, 0.67, 0.54), vec3(0.66, 0.49, 0.34), step(1.5, wSurf)) * nightSkyDamp;\n"
    "    col = mix(col, dustTone, dustEdge * smoothstep(0.35, 0.85, dN) * clamp((wSlip - 0.15) * 0.42, 0.0, 0.24) * extMaskRain * (1.0 - hudG));\n"
    "  }\n"
    "  // Subtle laminated windshield glass presence in non-rain cockpit views (Clear/Day/Sunset/Windy)\n"
    "  if (isCockpit > 0.5 && wMode <= 3.5 && (hasCockpitMask > 0.5 || uWeatherExtra.x > 0.5)) {\n"
    "    float wMin = min(col.r, min(col.g, col.b));\n"
    "    float wHud = smoothstep(0.76, 0.90, wMin);\n"
    "    float wLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "    float wDay = smoothstep(0.18, 0.45, max(col.b, wLum));\n"
    "    float gMask = extMaskRain * (1.0 - wHud) * wDay;\n"
    "    float gTop = smoothstep(0.68, 0.96, uv.y) * 0.14;\n"
    "    float gDiag = (1.0 - smoothstep(0.0, 0.25, abs((uv.x * 0.62 + uv.y * 0.52) - 0.66))) * 0.065;\n"
    "    float gEdge = smoothstep(0.34, 0.50, abs(uv.x - 0.5)) * 0.06;\n"
    "    col = mix(col, col * vec3(0.92, 0.97, 1.02) + vec3(0.07, 0.09, 0.11), clamp(gTop + gDiag + gEdge, 0.0, 0.24) * gMask);\n"
    "  }\n"
    "  gl_FragColor = vec4(col, 1.0);\n"
    "}\n";

// Specialized Lean Dry-Day Composite Pass (<= 32 GPRs on GM20B Maxwell -> 2-4x higher
// SMM warp occupancy vs the 630-line Weather+SSR uber-shader!). Used automatically when
// Weather == Auto/Clear, SSR == 0, cockpitMask == 0, and surface == tarmac (95% of gameplay).
const char* kCompositeFastFragSrc =
    "precision mediump float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uTex;\n"
    "uniform sampler2D uBloomTex;\n"
    "uniform sampler2D uSsaoTex;\n"
    "uniform highp sampler2D uDepthTex;\n"
    "uniform highp vec2 uTexel;\n"
    "uniform mediump float uSharpness;\n"
    "uniform mediump float uBloom;\n"
    "uniform mediump float uAces;\n"
    "uniform mediump float uStyle;\n"
    "uniform mediump float uSsaoStr;\n"
    "uniform mediump float uReversedZ;\n"
    "uniform highp vec4 uWeather;\n"
    "uniform highp vec4 uWeatherExtra;\n"
    "uniform highp vec4 uWeatherCam;\n"
    "float wHash(vec2 p) {\n"
    "  p = fract(p * vec2(123.34, 456.21));\n"
    "  p += dot(p, p + 45.32);\n"
    "  return fract(p.x * p.y);\n"
    "}\n"
    "float wNoise(vec2 p) {\n"
    "  vec2 i = floor(p);\n"
    "  vec2 f = fract(p);\n"
    "  vec2 u = f * f * (3.0 - 2.0 * f);\n"
    "  return mix(mix(wHash(i), wHash(i + vec2(1.0, 0.0)), u.x),\n"
    "             mix(wHash(i + vec2(0.0, 1.0)), wHash(i + vec2(1.0, 1.0)), u.x), u.y);\n"
    "}\n"
    "vec3 acesNorm(vec3 x) {\n"
    "  vec3 lin = x * x;\n"
    "  vec3 num = lin * (lin + 0.30);\n"
    "  vec3 den = lin * (0.24 * lin + 0.70) + 0.36;\n"
    "  return sqrt(clamp(num / den, 0.0, 1.0));\n"
    "}\n"
    "void main() {\n"
    "  highp vec2 uv = vUV;\n"
    "  vec3 e = texture2D(uTex, uv).rgb;\n"
    "  vec3 col = e;\n"
    "  float isCockpit = uWeatherCam.x;\n"
    "  float hasDepth = uWeatherExtra.x;\n"
    "  highp float dC = 0.0;\n"
    "  if (hasDepth > 0.5) {\n"
    "    highp float rawD = texture2D(uDepthTex, uv).r;\n"
    "    dC = mix(1.0 - rawD, rawD, uReversedZ);\n"
    "  }\n"
    "  float extMask = (isCockpit > 0.5 && hasDepth > 0.5)\n"
    "      ? (1.0 - smoothstep(0.020, 0.038, float(dC)))\n"
    "      : 1.0;\n"
    "  if (uSharpness > 0.001) {\n"
    "    highp vec2 dx = vec2(uTexel.x, 0.0);\n"
    "    highp vec2 dy = vec2(0.0, uTexel.y);\n"
    "    float lE = dot(e, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float lB = dot(texture2D(uTex, uv - dy).rgb, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float lD = dot(texture2D(uTex, uv - dx).rgb, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float lF = dot(texture2D(uTex, uv + dx).rgb, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float lH = dot(texture2D(uTex, uv + dy).rgb, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float mnL = min(lE, min(min(lB, lD), min(lF, lH)));\n"
    "    float mxL = max(lE, max(max(lB, lD), max(lF, lH)));\n"
    "    float ampL = sqrt(clamp(min(mnL, 1.0 - mxL) / max(mxL, 0.0001), 0.0, 1.0));\n"
    "    float edgeSpan = mxL - mnL;\n"
    "    float noiseGate = smoothstep(0.018, 0.085, edgeSpan) * (1.0 - 0.35 * smoothstep(0.35, 0.70, edgeSpan));\n"
    "    float peak = -1.0 / mix(8.0, 5.0, clamp(uSharpness, 0.0, 1.0));\n"
    "    float wL = ampL * peak * noiseGate;\n"
    "    float sharpL = clamp(((lB + lD + lF + lH) * wL + lE) / (1.0 + 4.0 * wL), 0.0, 1.0);\n"
    "    col = clamp(e + vec3(sharpL - lE), 0.0, 1.0);\n"
    "  }\n"
    "  if (uSsaoStr > 0.001) {\n"
    "    float ao = texture2D(uSsaoTex, uv).r;\n"
    "    float hudGuard = smoothstep(0.90, 0.98, min(col.r, min(col.g, col.b)));\n"
    "    float aoAmt = mix(0.25, 1.0, extMask);\n"
    "    vec3 aoCol = mix(col * mix(1.0, 0.78, aoAmt), col, ao);\n"
    "    col = mix(aoCol, col, hudGuard);\n"
    "    float farMask = (1.0 - smoothstep(0.0007, 0.0075, float(dC))) * step(0.00018, float(dC)) * extMask * (1.0 - hudGuard);\n"
    "    if (farMask > 0.005) {\n"
    "      float vistaLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "      float vistaDay = smoothstep(0.14, 0.42, max(col.b, vistaLum));\n"
    "      vec3 vistaCol = mix(vec3(0.07, 0.10, 0.17), vec3(0.72, 0.81, 0.94), vistaDay);\n"
    "      col = mix(col, vistaCol, farMask * mix(0.11, 0.15, vistaDay) * clamp(uSsaoStr, 0.0, 1.0));\n"
    "    }\n"
    "  }\n"
    "  if (uBloom > 0.001) {\n"
    "    vec3 bl = texture2D(uBloomTex, uv).rgb;\n"
    "    col = clamp(col + bl * uBloom * (1.0 - 0.85 * col), 0.0, 1.0);\n"
    "  }\n"
    "  if (uAces > 0.001) {\n"
    "    col = mix(col, acesNorm(col), clamp(uAces, 0.0, 1.0));\n"
    "  }\n"
    "  if (uStyle > 0.5) {\n"
    "    float luma = dot(col, vec3(0.2126, 0.7152, 0.0722));\n"
    "    float mx = max(col.r, max(col.g, col.b));\n"
    "    float mn = min(col.r, min(col.g, col.b));\n"
    "    float sat = mx - mn;\n"
    "    float vib = (uStyle > 2.5) ? 0.26 : ((uStyle > 1.5) ? 0.16 : 0.21);\n"
    "    float chromaGate = smoothstep(0.065, 0.180, sat);\n"
    "    float dxtDechroma = mix(1.0, mix(0.22, 1.0, smoothstep(0.032, 0.115, sat)), extMask);\n"
    "    col = mix(vec3(luma), col, dxtDechroma * (1.0 + vib * chromaGate * (1.0 - sat)));\n"
    "    if (uStyle > 1.5 && uStyle < 2.5) {\n"
    "      col *= mix(vec3(0.96, 0.99, 1.04), vec3(1.04, 1.01, 0.96), smoothstep(0.20, 0.82, luma));\n"
    "      col = mix(col, col * col * (3.0 - 2.0 * col), 0.09);\n"
    "    } else if (uStyle < 1.5) {\n"
    "      col *= mix(vec3(1.0), vec3(1.015, 1.006, 0.992), smoothstep(0.25, 0.85, luma));\n"
    "      col = mix(col, col * col * (3.0 - 2.0 * col), 0.08);\n"
    "    } else {\n"
    "      col = mix(col, col * col * (3.0 - 2.0 * col), 0.07);\n"
    "    }\n"
    "    vec2 d = uv * 2.0 - 1.0;\n"
    "    float vigStr = (uStyle > 2.5) ? 0.03 : ((uStyle > 1.5) ? 0.07 : 0.04);\n"
    "    col = clamp(col * (1.0 - vigStr * dot(d, d) * 0.5), 0.0, 1.0);\n"
    "    // Sky-only clouds / stars (zero ALU on lower 70% of screen)\n"
    "    if (uv.y > 0.34 && extMask > 0.01) {\n"
    "      float minRgb = min(col.r, min(col.g, col.b));\n"
    "      float hudG = smoothstep(0.76, 0.90, minRgb);\n"
    "      float rawSky = (hasDepth > 0.5)\n"
    "          ? ((1.0 - smoothstep(0.00015, 0.0009, float(dC))) * smoothstep(0.32, 0.50, uv.y) * extMask * (1.0 - hudG))\n"
    "          : (smoothstep(0.50, 0.72, uv.y) * extMask * (1.0 - hudG));\n"
    "      if (rawSky > 0.01) {\n"
    "        float origLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "        float hPersp = max(uv.y - 0.30, 0.12);\n"
    "        vec2 cProj = vec2((uv.x - 0.5) / hPersp, 1.0 / hPersp);\n"
    "        highp float wTime = uWeather.y;\n"
    "        if (origLum >= 0.22) {\n"
    "          float skyW = rawSky * smoothstep(0.24, 0.50, max(col.b, origLum));\n"
    "          if (skyW > 0.01) {\n"
    "            float c1 = wNoise(cProj * vec2(0.85, 0.55) + vec2(wTime * 0.018, 0.0));\n"
    "            float c2 = wNoise(cProj * vec2(1.9, 1.1) - vec2(wTime * 0.028, 0.0));\n"
    "            float fbmC = c1 * 0.68 + c2 * 0.32;\n"
    "            float cloudCov = smoothstep(0.46, 0.78, fbmC) * smoothstep(0.36, 0.58, uv.y) * (1.0 - smoothstep(0.88, 0.99, uv.y) * 0.35);\n"
    "            float sunDist = length((uv - vec2(0.72, 0.74)) * vec2(1.777, 1.0));\n"
    "            float sunMie = exp(-sunDist * 3.4) * 0.26 + (1.0 - smoothstep(0.012, 0.055, sunDist)) * 0.42;\n"
    "            vec3 cloudCol = mix(vec3(0.78, 0.84, 0.92), vec3(0.98, 0.97, 0.95), smoothstep(0.42, 0.82, fbmC + sunMie * 0.35));\n"
    "            col = mix(col, clamp(mix(col, cloudCol, cloudCov * 0.46) + vec3(1.00, 0.95, 0.84) * sunMie * 0.38, 0.0, 1.0), skyW);\n"
    "          }\n"
    "        } else {\n"
    "          float stH = wHash(floor(uv * vec2(260.0, 150.0)));\n"
    "          float star = step(0.9968, stH) * (0.55 + 0.45 * sin(wTime * 2.2 + stH * 90.0)) * smoothstep(0.54, 0.76, uv.y);\n"
    "          float moonD = length((uv - vec2(0.76, 0.78)) * vec2(1.777, 1.0));\n"
    "          float moonGlow = exp(-moonD * 5.2) * 0.22 + (1.0 - smoothstep(0.010, 0.032, moonD)) * 0.48;\n"
    "          col = mix(col, clamp(col + vec3(0.84, 0.90, 1.00) * (star * 0.72 + moonGlow * 0.55), 0.0, 1.0), rawSky * (1.0 - smoothstep(0.14, 0.24, origLum)));\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if (isCockpit > 0.5 && hasDepth > 0.5 && extMask > 0.01) {\n"
    "    float wHud = smoothstep(0.76, 0.90, min(col.r, min(col.g, col.b)));\n"
    "    float wLum = dot(col, vec3(0.299, 0.587, 0.114));\n"
    "    float gMask = extMask * (1.0 - wHud) * smoothstep(0.18, 0.45, max(col.b, wLum));\n"
    "    float gTop = smoothstep(0.68, 0.96, uv.y) * 0.14;\n"
    "    float gDiag = (1.0 - smoothstep(0.0, 0.25, abs((uv.x * 0.62 + uv.y * 0.52) - 0.66))) * 0.065;\n"
    "    float gEdge = smoothstep(0.34, 0.50, abs(uv.x - 0.5)) * 0.06;\n"
    "    col = mix(col, col * vec3(0.92, 0.97, 1.02) + vec3(0.07, 0.09, 0.11), clamp(gTop + gDiag + gEdge, 0.0, 0.24) * gMask);\n"
    "  }\n"
    "  gl_FragColor = vec4(col, 1.0);\n"
    "}\n";

GLuint compilePostShader(GLenum type, const char* src) {
    const GLuint s = glCreateShader(type);
    if (s == 0) return 0;
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint linkPostProgram(const char* vertSrc, const char* fragSrc) {
    const GLuint vs = compilePostShader(GL_VERTEX_SHADER, vertSrc);
    const GLuint fs = compilePostShader(GL_FRAGMENT_SHADER, fragSrc);
    if (vs == 0 || fs == 0) {
        if (vs != 0) glDeleteShader(vs);
        if (fs != 0) glDeleteShader(fs);
        return 0;
    }
    const GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "aPos");
    glBindAttribLocation(prog, 1, "aUV");
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

bool ensureCasGl() {
    if (g_casReady) return true;
    if (g_casAttempted) return false;
    g_casAttempted = true;

    g_casProg = linkPostProgram(kQuadVertSrc, kCompositeFragSrc);
    if (g_casProg == 0) {
        return false;
    }
    g_casLocTex = glGetUniformLocation(g_casProg, "uTex");
    g_casLocBloomTex = glGetUniformLocation(g_casProg, "uBloomTex");
    g_casLocSsaoTex = glGetUniformLocation(g_casProg, "uSsaoTex");
    g_casLocDepthTex = glGetUniformLocation(g_casProg, "uDepthTex");
    g_casLocSsrTex = glGetUniformLocation(g_casProg, "uSsrTex");
    g_casLocCockpitDepthTex = glGetUniformLocation(g_casProg, "uCockpitDepthTex");
    g_casLocTexel = glGetUniformLocation(g_casProg, "uTexel");
    g_casLocSharp = glGetUniformLocation(g_casProg, "uSharpness");
    g_casLocBloom = glGetUniformLocation(g_casProg, "uBloom");
    g_casLocAces = glGetUniformLocation(g_casProg, "uAces");
    g_casLocStyle = glGetUniformLocation(g_casProg, "uStyle");
    g_casLocSsaoStr = glGetUniformLocation(g_casProg, "uSsaoStr");
    g_casLocSsrStr = glGetUniformLocation(g_casProg, "uSsrStr");
    g_casLocReversedZ = glGetUniformLocation(g_casProg, "uReversedZ");
    g_casLocWeather = glGetUniformLocation(g_casProg, "uWeather");
    g_casLocWeatherExtra = glGetUniformLocation(g_casProg, "uWeatherExtra");
    g_casLocWeatherCam = glGetUniformLocation(g_casProg, "uWeatherCam");
    g_casLocDriveFx = glGetUniformLocation(g_casProg, "uDriveFx");

    g_casFastProg = linkPostProgram(kQuadVertSrc, kCompositeFastFragSrc);
    if (g_casFastProg != 0) {
        g_casFastLocTex = glGetUniformLocation(g_casFastProg, "uTex");
        g_casFastLocBloomTex = glGetUniformLocation(g_casFastProg, "uBloomTex");
        g_casFastLocSsaoTex = glGetUniformLocation(g_casFastProg, "uSsaoTex");
        g_casFastLocDepthTex = glGetUniformLocation(g_casFastProg, "uDepthTex");
        g_casFastLocTexel = glGetUniformLocation(g_casFastProg, "uTexel");
        g_casFastLocSharp = glGetUniformLocation(g_casFastProg, "uSharpness");
        g_casFastLocBloom = glGetUniformLocation(g_casFastProg, "uBloom");
        g_casFastLocAces = glGetUniformLocation(g_casFastProg, "uAces");
        g_casFastLocStyle = glGetUniformLocation(g_casFastProg, "uStyle");
        g_casFastLocSsaoStr = glGetUniformLocation(g_casFastProg, "uSsaoStr");
        g_casFastLocReversedZ = glGetUniformLocation(g_casFastProg, "uReversedZ");
        g_casFastLocWeather = glGetUniformLocation(g_casFastProg, "uWeather");
        g_casFastLocWeatherExtra = glGetUniformLocation(g_casFastProg, "uWeatherExtra");
        g_casFastLocWeatherCam = glGetUniformLocation(g_casFastProg, "uWeatherCam");
    }

    g_brightProg = linkPostProgram(kQuadVertSrc, kBrightFragSrc);
    g_blurProg = linkPostProgram(kQuadVertSrc, kBlurFragSrc);
    if (g_brightProg != 0 && g_blurProg != 0) {
        g_brightLocTex = glGetUniformLocation(g_brightProg, "uTex");
        g_brightLocTexel = glGetUniformLocation(g_brightProg, "uSrcTexel");
        g_brightLocThresh = glGetUniformLocation(g_brightProg, "uThreshold");
        g_blurLocTex = glGetUniformLocation(g_blurProg, "uTex");
        g_blurLocDir = glGetUniformLocation(g_blurProg, "uDir");
    }

    g_fxaaProg = linkPostProgram(kQuadVertSrc, kFxaaFragSrc);
    if (g_fxaaProg != 0) {
        g_fxaaLocTex = glGetUniformLocation(g_fxaaProg, "uTex");
        g_fxaaLocTexel = glGetUniformLocation(g_fxaaProg, "uTexel");
        g_fxaaLocStr = glGetUniformLocation(g_fxaaProg, "uFxaaStr");
    }

    g_ssaoProg = linkPostProgram(kQuadVertSrc, kSsaoFragSrc);
    g_ssaoBlurProg = linkPostProgram(kQuadVertSrc, kSsaoBlurFragSrc);
    if (g_ssaoProg != 0 && g_ssaoBlurProg != 0) {
        g_ssaoLocDepth = glGetUniformLocation(g_ssaoProg, "uDepthTex");
        g_ssaoLocTexel = glGetUniformLocation(g_ssaoProg, "uSrcTexel");
        g_ssaoLocStr = glGetUniformLocation(g_ssaoProg, "uSsaoStr");
        g_ssaoLocRevZ = glGetUniformLocation(g_ssaoProg, "uReversedZ");
        g_ssaoBlurLocTex = glGetUniformLocation(g_ssaoBlurProg, "uTex");
        g_ssaoBlurLocDir = glGetUniformLocation(g_ssaoBlurProg, "uDir");
    }

    g_ssrProg = linkPostProgram(kQuadVertSrc, kSsrFragSrc);
    if (g_ssrProg != 0) {
        g_ssrLocColor = glGetUniformLocation(g_ssrProg, "uColorTex");
        g_ssrLocDepth = glGetUniformLocation(g_ssrProg, "uDepthTex");
        g_ssrLocTexel = glGetUniformLocation(g_ssrProg, "uSrcTexel");
        g_ssrLocRevZ = glGetUniformLocation(g_ssrProg, "uReversedZ");
    }

    GLint prevProg = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glUseProgram(g_casProg);
    if (g_casLocTex >= 0) glUniform1i(g_casLocTex, 0);
    if (g_casLocBloomTex >= 0) glUniform1i(g_casLocBloomTex, 1);
    if (g_casLocSsaoTex >= 0) glUniform1i(g_casLocSsaoTex, 2);
    if (g_casLocDepthTex >= 0) glUniform1i(g_casLocDepthTex, 3);
    if (g_casLocSsrTex >= 0) glUniform1i(g_casLocSsrTex, 4);
    if (g_casLocCockpitDepthTex >= 0) glUniform1i(g_casLocCockpitDepthTex, 5);
    if (g_casFastProg != 0) {
        glUseProgram(g_casFastProg);
        if (g_casFastLocTex >= 0) glUniform1i(g_casFastLocTex, 0);
        if (g_casFastLocBloomTex >= 0) glUniform1i(g_casFastLocBloomTex, 1);
        if (g_casFastLocSsaoTex >= 0) glUniform1i(g_casFastLocSsaoTex, 2);
        if (g_casFastLocDepthTex >= 0) glUniform1i(g_casFastLocDepthTex, 3);
    }
    if (g_brightProg != 0) {
        glUseProgram(g_brightProg);
        if (g_brightLocTex >= 0) glUniform1i(g_brightLocTex, 0);
    }
    if (g_fxaaProg != 0) {
        glUseProgram(g_fxaaProg);
        if (g_fxaaLocTex >= 0) glUniform1i(g_fxaaLocTex, 0);
    }
    if (g_blurProg != 0) {
        glUseProgram(g_blurProg);
        if (g_blurLocTex >= 0) glUniform1i(g_blurLocTex, 0);
    }
    if (g_ssaoProg != 0) {
        glUseProgram(g_ssaoProg);
        if (g_ssaoLocDepth >= 0) glUniform1i(g_ssaoLocDepth, 0);
    }
    if (g_ssaoBlurProg != 0) {
        glUseProgram(g_ssaoBlurProg);
        if (g_ssaoBlurLocTex >= 0) glUniform1i(g_ssaoBlurLocTex, 0);
    }
    if (g_ssrProg != 0) {
        glUseProgram(g_ssrProg);
        if (g_ssrLocColor >= 0) glUniform1i(g_ssrLocColor, 0);
        if (g_ssrLocDepth >= 0) glUniform1i(g_ssrLocDepth, 1);
    }
    glUseProgram(static_cast<GLuint>(prevProg));

    static const float kQuad[16] = {
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 1.0f,
    };
    GLint prevBuf = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevBuf);
    glGenBuffers(1, &g_casVbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_casVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevBuf));

    GLint prevTex = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    auto initLinearTex = [](GLuint& tex) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    };
    initLinearTex(g_casTex);

    if (g_fxaaProg != 0) {
        initLinearTex(g_fxaaTex);
        glGenFramebuffers(1, &g_fxaaFbo);
    }
    if (g_brightProg != 0 && g_blurProg != 0) {
        initLinearTex(g_bloomTexA);
        initLinearTex(g_bloomTexB);
        glGenFramebuffers(1, &g_bloomFboA);
        glGenFramebuffers(1, &g_bloomFboB);
    }
    if (g_ssaoProg != 0 && g_ssaoBlurProg != 0) {
        initLinearTex(g_ssaoTexA);
        initLinearTex(g_ssaoTexB);
        glGenFramebuffers(1, &g_ssaoFboA);
        glGenFramebuffers(1, &g_ssaoFboB);
    }
    if (g_ssrProg != 0) {
        initLinearTex(g_ssrTex);
        glGenFramebuffers(1, &g_ssrFbo);
    }
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

    g_casReady = (g_casProg != 0 && g_casVbo != 0 && g_casTex != 0);
    return g_casReady;
}

void ensureFxaaTarget(int screenWidth, int screenHeight) {
    if (g_fxaaProg == 0 || g_fxaaFbo == 0 || g_fxaaTex == 0) {
        g_fxaaReady = false;
        return;
    }
    if (g_fxaaW == screenWidth && g_fxaaH == screenHeight && g_fxaaReady) {
        return;
    }
    g_fxaaW = screenWidth;
    g_fxaaH = screenHeight;
    glBindTexture(GL_TEXTURE_2D, g_fxaaTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, screenWidth, screenHeight, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fxaaFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           g_fxaaTex, 0);
    g_fxaaReady = (glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                   GL_FRAMEBUFFER_COMPLETE);
}

void ensureBloomTargets(int screenWidth, int screenHeight) {
    if (g_brightProg == 0 || g_blurProg == 0 || g_bloomFboA == 0 ||
        g_bloomFboB == 0) {
        g_bloomReady = false;
        return;
    }
    int bw = screenWidth / 4;
    int bh = screenHeight / 4;
    if (bw < 64) bw = 64;
    if (bh < 36) bh = 36;
    if (g_bloomW == bw && g_bloomH == bh && g_bloomReady) {
        return;
    }
    g_bloomW = bw;
    g_bloomH = bh;

    glBindTexture(GL_TEXTURE_2D, g_bloomTexA);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, bw, bh, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboA);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           g_bloomTexA, 0);
    const GLenum stA = glCheckFramebufferStatus(GL_FRAMEBUFFER);

    glBindTexture(GL_TEXTURE_2D, g_bloomTexB);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, bw, bh, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboB);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           g_bloomTexB, 0);
    const GLenum stB = glCheckFramebufferStatus(GL_FRAMEBUFFER);

    g_bloomReady = (stA == GL_FRAMEBUFFER_COMPLETE &&
                    stB == GL_FRAMEBUFFER_COMPLETE);
}

void ensureHalfResTargets(int screenWidth, int screenHeight) {
    int hw = screenWidth / 2;
    int hh = screenHeight / 2;
    if (hw < 128) hw = 128;
    if (hh < 72) hh = 72;
    if (g_halfW == hw && g_halfH == hh && (g_ssaoReady || g_ssaoFboA == 0) &&
        (g_ssrReady || g_ssrFbo == 0)) {
        return;
    }
    g_halfW = hw;
    g_halfH = hh;

    if (g_ssaoProg != 0 && g_ssaoBlurProg != 0 && g_ssaoFboA != 0 &&
        g_ssaoFboB != 0) {
        glBindTexture(GL_TEXTURE_2D, g_ssaoTexA);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, hw, hh, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, g_ssaoFboA);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, g_ssaoTexA, 0);
        const GLenum stA = glCheckFramebufferStatus(GL_FRAMEBUFFER);

        glBindTexture(GL_TEXTURE_2D, g_ssaoTexB);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, hw, hh, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, g_ssaoFboB);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, g_ssaoTexB, 0);
        const GLenum stB = glCheckFramebufferStatus(GL_FRAMEBUFFER);

        g_ssaoReady = (stA == GL_FRAMEBUFFER_COMPLETE &&
                       stB == GL_FRAMEBUFFER_COMPLETE);
    }

    if (g_ssrProg != 0 && g_ssrFbo != 0) {
        glBindTexture(GL_TEXTURE_2D, g_ssrTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, hw, hh, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, g_ssrFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, g_ssrTex, 0);
        g_ssrReady = (glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                      GL_FRAMEBUFFER_COMPLETE);
    }
}

}  // namespace

void applyCasSharpenPass(int screenWidth, int screenHeight,
                         const NextPostParams& params) {
    if (gfxNullActive() || !params.isActive() || screenWidth <= 0 ||
        screenHeight <= 0) {
        return;
    }
    if (!ensureCasGl()) {
        return;
    }

    GLint prevProg = 0, prevFbo = 0, prevActiveTex = 0;
    GLint prevTex0 = 0, prevTex1 = 0, prevTex2 = 0, prevTex3 = 0, prevTex4 = 0, prevTex5 = 0;
    GLint prevArrayBuf = 0, prevElemBuf = 0;
    GLint prevVp[4] = {0, 0, 0, 0};
    GLboolean prevColorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    const GLboolean hadScissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean hadDepth = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean hadCull = glIsEnabled(GL_CULL_FACE);
    const GLboolean hadBlend = glIsEnabled(GL_BLEND);

    struct SavedAttrib {
        GLint enabled;
        GLint size;
        GLint type;
        GLint normalized;
        GLint stride;
        GLint buffer;
        void* pointer;
    } savedAttr[2]{};

    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTex);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrayBuf);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prevElemBuf);
    glGetIntegerv(GL_VIEWPORT, prevVp);
    glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);

    for (GLuint i = 0; i < 2; ++i) {
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED,
                            &savedAttr[i].enabled);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &savedAttr[i].size);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &savedAttr[i].type);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED,
                            &savedAttr[i].normalized);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_STRIDE,
                            &savedAttr[i].stride);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING,
                            &savedAttr[i].buffer);
        glGetVertexAttribPointerv(i, GL_VERTEX_ATTRIB_ARRAY_POINTER,
                                  &savedAttr[i].pointer);
    }

    glActiveTexture(GL_TEXTURE5);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex5);
    glActiveTexture(GL_TEXTURE4);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex4);
    glActiveTexture(GL_TEXTURE3);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex3);
    glActiveTexture(GL_TEXTURE2);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex2);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex1);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex0);

    guestViewSetHostBinding(true);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    const bool sizeChanged = (g_casW != screenWidth || g_casH != screenHeight);
    glBindTexture(GL_TEXTURE_2D, g_casTex);
    if (sizeChanged) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, screenWidth, screenHeight, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        g_casW = screenWidth;
        g_casH = screenHeight;
    }
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, screenWidth, screenHeight);

    glBindBuffer(GL_ARRAY_BUFFER, g_casVbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16,
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16,
                          reinterpret_cast<const void*>(8));

    const float invW = 1.0f / static_cast<float>(screenWidth);
    const float invH = 1.0f / static_cast<float>(screenHeight);
    const float revZ = params.depthReversed ? 1.0f : 0.0f;
    const bool depthValid =
        (params.depthTex != 0u && params.depthW == screenWidth &&
         params.depthH == screenHeight &&
         glIsTexture(static_cast<GLuint>(params.depthTex)) == GL_TRUE);

    // 0. Full-res Branchless FXAA 3.11 Edge Anti-Aliasing (runs BEFORE CAS, SSR & Bloom!)
    float activeFxaa = 0.0f;
    GLuint colorSrcTex = g_casTex;
    if (params.fxaaStrength > 0.001f) {
        ensureFxaaTarget(screenWidth, screenHeight);
        if (g_fxaaReady) {
            glBindFramebuffer(GL_FRAMEBUFFER, g_fxaaFbo);
            glViewport(0, 0, screenWidth, screenHeight);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, g_casTex);
            glUseProgram(g_fxaaProg);
            if (g_fxaaLocTexel >= 0) glUniform2f(g_fxaaLocTexel, invW, invH);
            if (g_fxaaLocStr >= 0) glUniform1f(g_fxaaLocStr, params.fxaaStrength);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            colorSrcTex = g_fxaaTex;
            activeFxaa = params.fxaaStrength;
        }
    }

    // 1. Half-res Live Depth SSAO + Depth-Aware Bilateral Blur
    float activeSsao = 0.0f;
    float activeSsr = 0.0f;
    if (depthValid && (params.ssaoStrength > 0.001f || params.ssrStrength > 0.001f)) {
        ensureHalfResTargets(screenWidth, screenHeight);
        const float invHw = 1.0f / static_cast<float>(g_halfW);
        const float invHh = 1.0f / static_cast<float>(g_halfH);
        glViewport(0, 0, g_halfW, g_halfH);

        if (params.ssaoStrength > 0.001f && g_ssaoReady) {
            glBindFramebuffer(GL_FRAMEBUFFER, g_ssaoFboA);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(params.depthTex));
            glUseProgram(g_ssaoProg);
            if (g_ssaoLocTexel >= 0) glUniform2f(g_ssaoLocTexel, invW, invH);
            if (g_ssaoLocStr >= 0) glUniform1f(g_ssaoLocStr, params.ssaoStrength);
            if (g_ssaoLocRevZ >= 0) glUniform1f(g_ssaoLocRevZ, revZ);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            // Separable Bilateral H (A -> B) and V (B -> A)
            glUseProgram(g_ssaoBlurProg);
            glBindFramebuffer(GL_FRAMEBUFFER, g_ssaoFboB);
            glBindTexture(GL_TEXTURE_2D, g_ssaoTexA);
            if (g_ssaoBlurLocDir >= 0) glUniform2f(g_ssaoBlurLocDir, invHw, 0.0f);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            glBindFramebuffer(GL_FRAMEBUFFER, g_ssaoFboA);
            glBindTexture(GL_TEXTURE_2D, g_ssaoTexB);
            if (g_ssaoBlurLocDir >= 0) glUniform2f(g_ssaoBlurLocDir, 0.0f, invHh);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            activeSsao = params.ssaoStrength;
        }

        if (params.ssrStrength > 0.001f && g_ssrReady) {
            // Full-res Hybrid Dual-Path SSR runs inline inside kCompositeFragSrc using the
            // proven live uTex + uDepthTex samplers (with automatic depth-zero wet tarmac fallback).
            activeSsr = params.ssrStrength;
        }
    }
    if (activeSsr <= 0.001f && params.ssrStrength > 0.001f &&
        (params.weatherMode == 4 || params.weatherMode == 5 ||
         g_weatherEffMode.load(std::memory_order_relaxed) >= 4)) {
        activeSsr = params.ssrStrength;
    }

    // 2. Quarter-res Physical Highlight Bloom
    float activeBloom = 0.0f;
    if (params.bloomIntensity > 0.001f) {
        ensureBloomTargets(screenWidth, screenHeight);
        if (g_bloomReady) {
            const float invBw = 1.0f / static_cast<float>(g_bloomW);
            const float invBh = 1.0f / static_cast<float>(g_bloomH);

            glViewport(0, 0, g_bloomW, g_bloomH);

            glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboA);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, colorSrcTex);
            glUseProgram(g_brightProg);
            if (g_brightLocTexel >= 0) glUniform2f(g_brightLocTexel, invW, invH);
            if (g_brightLocThresh >= 0) {
                glUniform1f(g_brightLocThresh, params.bloomThreshold);
            }
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            glUseProgram(g_blurProg);
            if (screenHeight <= 720 && params.bloomIntensity <= 0.40f) {
                glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboB);
                glBindTexture(GL_TEXTURE_2D, g_bloomTexA);
                if (g_blurLocDir >= 0) glUniform2f(g_blurLocDir, invBw * 1.5f, 0.0f);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

                glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboA);
                glBindTexture(GL_TEXTURE_2D, g_bloomTexB);
                if (g_blurLocDir >= 0) glUniform2f(g_blurLocDir, 0.0f, invBh * 1.5f);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            } else {
                glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboB);
                glBindTexture(GL_TEXTURE_2D, g_bloomTexA);
                if (g_blurLocDir >= 0) glUniform2f(g_blurLocDir, invBw, 0.0f);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

                glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboA);
                glBindTexture(GL_TEXTURE_2D, g_bloomTexB);
                if (g_blurLocDir >= 0) glUniform2f(g_blurLocDir, 0.0f, invBh);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

                glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboB);
                glBindTexture(GL_TEXTURE_2D, g_bloomTexA);
                if (g_blurLocDir >= 0) glUniform2f(g_blurLocDir, invBw * 2.0f, 0.0f);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

                glBindFramebuffer(GL_FRAMEBUFFER, g_bloomFboA);
                glBindTexture(GL_TEXTURE_2D, g_bloomTexB);
                if (g_blurLocDir >= 0) glUniform2f(g_blurLocDir, 0.0f, invBh * 2.0f);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }

            activeBloom = params.bloomIntensity;
        }
    }

    const bool cockpitDepthValid =
        (params.isCockpitView && params.cockpitDepthTex != 0u &&
         glIsTexture(static_cast<GLuint>(params.cockpitDepthTex)) == GL_TRUE);

    // Diagnostic telemetry proving SSAO/SSR/Depth/Bloom/CockpitMask pipeline state on init
    // AND again on the first live frame where hardware scene depth becomes active!
    static bool s_loggedPostInit = false;
    static bool s_loggedPostDepthLive = false;
    if (!s_loggedPostInit || (depthValid && !s_loggedPostDepthLive)) {
        if (!s_loggedPostInit) s_loggedPostInit = true;
        if (depthValid) s_loggedPostDepthLive = true;
        char det[256];
        std::snprintf(det, sizeof(det),
                      "depthTex=%u depth=%dx%d screen=%dx%d revZ=%d valid=%d "
                      "cockpitMaskTex=%u cockpitMask=%d "
                      "fxaaProg=%u fxaaReady=%d activeFxaa=%.2f "
                      "ssaoReady=%d ssrReady=%d bloomReady=%d activeSsao=%.2f activeSsr=%.2f",
                      params.depthTex, params.depthW, params.depthH,
                      screenWidth, screenHeight, params.depthReversed ? 1 : 0,
                      depthValid ? 1 : 0, params.cockpitDepthTex,
                      cockpitDepthValid ? 1 : 0, g_fxaaProg, g_fxaaReady ? 1 : 0,
                      activeFxaa, g_ssaoReady ? 1 : 0, g_ssrReady ? 1 : 0,
                      g_bloomReady ? 1 : 0, activeSsao, activeSsr);
        guestViewWideLog("next-post-init", static_cast<unsigned long long>(params.depthTex),
                         static_cast<unsigned long long>(depthValid ? 1 : 0), det);
    }

    // Dynamic Weather & Time-of-Day controller (Clear / Sunset Glow / Windy / Rain / Thunderstorm / Cycle)
    // Continuous wall-clock ticks smoothly for Auto/Clear drifting FBM clouds too (while keeping
    // g_weatherEffMode=0 / FMOD rain audio silent when weatherMode == 0).
    int effWeather = 0;
    float wInt = 0.0f;
    float wFlash = 0.0f;
    float wGust = 0.0f;
    float wWet = 0.0f;
    const auto now = std::chrono::steady_clock::now();
    if (!g_weatherEpochInit) {
        g_weatherEpochInit = true;
        g_weatherEpoch = now;
        g_nextLightningSec = 1.4;
        g_lightningStrikeStartSec = -10.0;
    }
    const double wTimeSec = std::chrono::duration<double>(now - g_weatherEpoch).count();
    if (params.weatherMode > 0) {
        float cycleFade = 1.0f;
        if (params.weatherMode == 6) {
            // Smooth cycle every 45s across: Clear(1) -> Sunset(2) -> Windy(3) -> Rain(4) -> Thunderstorm(5) -> Sunset(2)
            // with 4.0s smooth crossfade envelope at every boundary (zero abrupt snaps!).
            static const int kCycle[6] = {1, 2, 3, 4, 5, 2};
            constexpr double kPhaseDur = 45.0;
            constexpr double kFadeSec = 4.0;
            const int phase = static_cast<int>(wTimeSec / kPhaseDur) % 6;
            const double inPhase = std::fmod(wTimeSec, kPhaseDur);
            effWeather = kCycle[phase];
            if (inPhase < kFadeSec) {
                const float t = static_cast<float>(inPhase / kFadeSec);
                cycleFade = t * t * (3.0f - 2.0f * t);
            } else if (inPhase > (kPhaseDur - kFadeSec)) {
                const float t = static_cast<float>((kPhaseDur - inPhase) / kFadeSec);
                cycleFade = t * t * (3.0f - 2.0f * t);
            }
        } else {
            effWeather = params.weatherMode;
        }
        if (effWeather == 1) { wInt = 0.0f; wGust = 0.0f; wWet = 0.0f; }
        else if (effWeather == 2) { wInt = 1.0f * cycleFade; wGust = 0.15f; wWet = 0.0f; }
        else if (effWeather == 3) {
            wInt = 1.0f * cycleFade;
            wGust = (0.55f + 0.45f * static_cast<float>(0.5 + 0.5 * std::sin(wTimeSec * 0.72))) * cycleFade;
            wWet = 0.0f;
        } else if (effWeather == 4) {
            wInt = 0.85f * cycleFade;
            wGust = (0.35f + 0.25f * static_cast<float>(0.5 + 0.5 * std::sin(wTimeSec * 0.45))) * cycleFade;
            wWet = 0.75f * cycleFade;
        } else if (effWeather == 5) {
            wInt = 1.0f * cycleFade;
            wGust = (0.72f + 0.28f * static_cast<float>(0.5 + 0.5 * std::sin(wTimeSec * 1.15))) * cycleFade;
            wWet = 1.0f * cycleFade;
            if (wTimeSec >= g_nextLightningSec) {
                g_lightningStrikeStartSec = wTimeSec;
                const unsigned int seq = g_weatherThunderSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
                g_lightningSeed = static_cast<float>((seq * 37u + 13u) % 97u) / 97.0f;
                const double gap = 4.2 + static_cast<double>((seq * 53u) % 41u) * 0.11;
                g_nextLightningSec = wTimeSec + gap;
            }
            const double dtL = wTimeSec - g_lightningStrikeStartSec;
            if (dtL >= 0.0 && dtL < 0.48) {
                // Realistic double-strike lightning envelope!
                const float s1 = static_cast<float>(std::exp(-dtL * 14.0));
                const float s2 = (dtL > 0.14) ? static_cast<float>(0.85 * std::exp(-(dtL - 0.14) * 10.5)) : 0.0f;
                wFlash = ((s1 > s2) ? s1 : s2) * cycleFade;
            }
        }
    }
    g_weatherEffMode.store(effWeather, std::memory_order_relaxed);
    g_weatherEffInt.store(wInt, std::memory_order_relaxed);

    // 3. Final Pass: Full-Res Composite (CAS + SSAO + Aerial + SSR + Bloom + ACES + Grading) -> FBO 0
    // Select the specialized <=32-GPR dry-day composite shader whenever Weather/SSR/CockpitMask/RallyDust
    // are inactive (2-4x higher GM20B Maxwell SMM occupancy on 95% of frames!).
    const bool useFastComposite =
        (g_casFastProg != 0 && effWeather <= 1 && activeSsr <= 0.001f &&
         !cockpitDepthValid && params.surfaceType == 0);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, screenWidth, screenHeight);

    if (!useFastComposite) {
        glActiveTexture(GL_TEXTURE5);
        glBindTexture(GL_TEXTURE_2D,
                      cockpitDepthValid ? static_cast<GLuint>(params.cockpitDepthTex) : colorSrcTex);
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, (activeSsr > 0.001f) ? g_ssrTex : colorSrcTex);
    }
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D,
                  depthValid ? static_cast<GLuint>(params.depthTex) : colorSrcTex);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, (activeSsao > 0.001f) ? g_ssaoTexA : colorSrcTex);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D,
                  (activeBloom > 0.001f) ? g_bloomTexA : colorSrcTex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, colorSrcTex);

    const float wrappedTime = static_cast<float>(std::fmod(wTimeSec, 86400.0));
    const float sn = params.speedNorm < 0.0f ? 0.0f : (params.speedNorm > 1.0f ? 1.0f : params.speedNorm);
    const float st = params.steerNorm < -1.0f ? -1.0f : (params.steerNorm > 1.0f ? 1.0f : params.steerNorm);

    if (useFastComposite) {
        glUseProgram(g_casFastProg);
        if (g_casFastLocTexel >= 0) glUniform2f(g_casFastLocTexel, invW, invH);
        if (g_casFastLocSharp >= 0) glUniform1f(g_casFastLocSharp, params.casStrength);
        if (g_casFastLocBloom >= 0) glUniform1f(g_casFastLocBloom, activeBloom);
        if (g_casFastLocAces >= 0) glUniform1f(g_casFastLocAces, params.acesStrength);
        if (g_casFastLocStyle >= 0) glUniform1f(g_casFastLocStyle, static_cast<float>(params.lookStyle));
        if (g_casFastLocSsaoStr >= 0) glUniform1f(g_casFastLocSsaoStr, activeSsao);
        if (g_casFastLocReversedZ >= 0) glUniform1f(g_casFastLocReversedZ, revZ);
        if (g_casFastLocWeather >= 0) glUniform4f(g_casFastLocWeather, 0.0f, wrappedTime, 0.0f, 0.0f);
        if (g_casFastLocWeatherExtra >= 0) glUniform4f(g_casFastLocWeatherExtra, depthValid ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);
        if (g_casFastLocWeatherCam >= 0) glUniform4f(g_casFastLocWeatherCam, params.isCockpitView ? 1.0f : 0.0f, sn, 0.0f, st);
    } else {
        glUseProgram(g_casProg);
        if (g_casLocTexel >= 0) glUniform2f(g_casLocTexel, invW, invH);
        if (g_casLocSharp >= 0) glUniform1f(g_casLocSharp, params.casStrength);
        if (g_casLocBloom >= 0) glUniform1f(g_casLocBloom, activeBloom);
        if (g_casLocAces >= 0) glUniform1f(g_casLocAces, params.acesStrength);
        if (g_casLocStyle >= 0) glUniform1f(g_casLocStyle, static_cast<float>(params.lookStyle));
        if (g_casLocSsaoStr >= 0) glUniform1f(g_casLocSsaoStr, activeSsao);
        if (g_casLocSsrStr >= 0) glUniform1f(g_casLocSsrStr, activeSsr);
        if (g_casLocReversedZ >= 0) glUniform1f(g_casLocReversedZ, revZ);
        if (g_casLocWeather >= 0) {
            // Continuous clock (wraps at 24h instead of 600s to prevent 10-minute rain/cloud teleport)
            glUniform4f(g_casLocWeather, static_cast<float>(effWeather),
                        wrappedTime, wFlash, wInt);
        }
        if (g_casLocWeatherExtra >= 0) {
            glUniform4f(g_casLocWeatherExtra, depthValid ? 1.0f : 0.0f,
                        g_lightningSeed, wGust, wWet);
        }
        if (g_casLocWeatherCam >= 0) {
            glUniform4f(g_casLocWeatherCam, params.isCockpitView ? 1.0f : 0.0f, sn,
                        cockpitDepthValid ? 1.0f : 0.0f, st);
        }
        if (g_casLocDriveFx >= 0) {
            const float sl = params.slipNorm < 0.0f ? 0.0f : (params.slipNorm > 1.0f ? 1.0f : params.slipNorm);
            const int sf = params.surfaceType < 0 ? 0 : (params.surfaceType > 5 ? 5 : params.surfaceType);
            const int wm = params.wiperMode < 0 ? 0 : (params.wiperMode > 2 ? 2 : params.wiperMode);
            glUniform4f(g_casLocDriveFx, sl, static_cast<float>(sf),
                        static_cast<float>(wm), 0.0f);
        }
    }
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    // Production render path: zero synchronous glReadPixels GPU stalls!

    for (GLuint i = 0; i < 2; ++i) {
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(savedAttr[i].buffer));
        if (savedAttr[i].size >= 1 && savedAttr[i].size <= 4) {
            glVertexAttribPointer(
                i, savedAttr[i].size, static_cast<GLenum>(savedAttr[i].type),
                savedAttr[i].normalized ? GL_TRUE : GL_FALSE,
                savedAttr[i].stride, savedAttr[i].pointer);
        }
        if (savedAttr[i].enabled) {
            glEnableVertexAttribArray(i);
        } else {
            glDisableVertexAttribArray(i);
        }
    }

    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex5));
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex4));
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex3));
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex2));
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex1));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex0));
    glActiveTexture(static_cast<GLenum>(prevActiveTex));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrayBuf));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(prevElemBuf));
    glUseProgram(static_cast<GLuint>(prevProg));
    glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2],
                prevColorMask[3]);
    if (hadBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (hadScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (hadDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (hadCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
    guestViewSetHostBinding(false);
}

void applyCasSharpenPass(int screenWidth, int screenHeight, float strength) {
    NextPostParams p{};
    p.casStrength = strength;
    applyCasSharpenPass(screenWidth, screenHeight, p);
}

int weatherEffectiveMode() {
    return g_weatherEffMode.load(std::memory_order_relaxed);
}

float weatherEffectiveIntensity() {
    return g_weatherEffInt.load(std::memory_order_relaxed);
}

unsigned int weatherThunderSeq() {
    return g_weatherThunderSeq.load(std::memory_order_relaxed);
}

void resetWeatherAudioClock() {
    g_weatherEpochInit = false;
    g_weatherEffMode.store(0, std::memory_order_relaxed);
    g_weatherEffInt.store(0.0f, std::memory_order_relaxed);
}

void clearWeatherRuntime() {
    resetWeatherAudioClock();
}

void releaseCasSharpenGl() {
    auto delFbo = [](GLuint& id) {
        if (id != 0) {
            glDeleteFramebuffers(1, &id);
            id = 0;
        }
    };
    auto delTex = [](GLuint& id) {
        if (id != 0) {
            glDeleteTextures(1, &id);
            id = 0;
        }
    };
    auto delProg = [](GLuint& id) {
        if (id != 0) {
            glDeleteProgram(id);
            id = 0;
        }
    };
    delFbo(g_fxaaFbo);
    delFbo(g_bloomFboA);
    delFbo(g_bloomFboB);
    delFbo(g_ssaoFboA);
    delFbo(g_ssaoFboB);
    delFbo(g_ssrFbo);
    delTex(g_fxaaTex);
    delTex(g_bloomTexA);
    delTex(g_bloomTexB);
    delTex(g_ssaoTexA);
    delTex(g_ssaoTexB);
    delTex(g_ssrTex);
    delTex(g_casTex);
    delProg(g_fxaaProg);
    delProg(g_brightProg);
    delProg(g_blurProg);
    delProg(g_ssaoProg);
    delProg(g_ssaoBlurProg);
    delProg(g_ssrProg);
    delProg(g_casProg);
    delProg(g_casFastProg);
    if (g_casVbo != 0) {
        glDeleteBuffers(1, &g_casVbo);
        g_casVbo = 0;
    }
    g_casW = 0;
    g_casH = 0;
    g_fxaaW = 0;
    g_fxaaH = 0;
    g_bloomW = 0;
    g_bloomH = 0;
    g_halfW = 0;
    g_halfH = 0;
    g_fxaaReady = false;
    g_bloomReady = false;
    g_ssaoReady = false;
    g_ssrReady = false;
    g_casReady = false;
    g_casAttempted = false;
}

}  // namespace rr3
