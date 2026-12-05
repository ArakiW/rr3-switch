#include "rr3/cas_sharpen.hpp"

#include "rr3/gfx_backend.hpp"
#include "rr3/guest_view_trace.hpp"

#include <GLES2/gl2.h>

#include <cstdio>

namespace rr3 {
namespace {

GLuint g_casProg = 0;
GLuint g_casVbo = 0;
GLuint g_casTex = 0;
GLint g_casLocTex = -1;
GLint g_casLocTexel = -1;
GLint g_casLocSharp = -1;
int g_casW = 0;
int g_casH = 0;
bool g_casReady = false;
bool g_casAttempted = false;

const char* kCasVertSrc =
    "attribute highp vec2 aPos;\n"
    "attribute highp vec2 aUV;\n"
    "varying highp vec2 vUV;\n"
    "void main() {\n"
    "  vUV = aUV;\n"
    "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
    "}\n";

// AMD FidelityFX CAS (5-tap contrast-adaptive sharpening) for GLES2.
// Keeps UV/texel coordinates in highp for exact 1080p sampling while running
// color math in mediump (FP16 dual-issue on Tegra X1 GM20B) for lower GPU cost.
const char* kCasFragSrc =
    "precision mediump float;\n"
    "varying highp vec2 vUV;\n"
    "uniform sampler2D uTex;\n"
    "uniform highp vec2 uTexel;\n"
    "uniform mediump float uSharpness;\n"
    "void main() {\n"
    "  highp vec2 uv = vUV;\n"
    "  highp vec2 dx = vec2(uTexel.x, 0.0);\n"
    "  highp vec2 dy = vec2(0.0, uTexel.y);\n"
    "  vec3 e = texture2D(uTex, uv).rgb;\n"
    "  vec3 b = texture2D(uTex, uv - dy).rgb;\n"
    "  vec3 d = texture2D(uTex, uv - dx).rgb;\n"
    "  vec3 f = texture2D(uTex, uv + dx).rgb;\n"
    "  vec3 h = texture2D(uTex, uv + dy).rgb;\n"
    "  vec3 mn = min(e, min(min(b, d), min(f, h)));\n"
    "  vec3 mx = max(e, max(max(b, d), max(f, h)));\n"
    "  vec3 dMin = mn;\n"
    "  vec3 dMax = vec3(1.0) - mx;\n"
    "  vec3 amp = sqrt(clamp(min(dMin, dMax) / max(mx, vec3(0.0001)), 0.0, 1.0));\n"
    "  float peak = -1.0 / mix(8.0, 5.0, clamp(uSharpness, 0.0, 1.0));\n"
    "  vec3 w = amp * peak;\n"
    "  vec3 rcpW = 1.0 / (1.0 + 4.0 * w);\n"
    "  vec3 col = clamp((b * w + d * w + f * w + h * w + e) * rcpW, 0.0, 1.0);\n"
    "  gl_FragColor = vec4(col, 1.0);\n"
    "}\n";

GLuint compileCasShader(GLenum type, const char* src) {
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

bool ensureCasGl() {
    if (g_casReady) return true;
    if (g_casAttempted) return false;
    g_casAttempted = true;

    const GLuint vs = compileCasShader(GL_VERTEX_SHADER, kCasVertSrc);
    const GLuint fs = compileCasShader(GL_FRAGMENT_SHADER, kCasFragSrc);
    if (vs == 0 || fs == 0) {
        if (vs != 0) glDeleteShader(vs);
        if (fs != 0) glDeleteShader(fs);
        return false;
    }
    g_casProg = glCreateProgram();
    glAttachShader(g_casProg, vs);
    glAttachShader(g_casProg, fs);
    glBindAttribLocation(g_casProg, 0, "aPos");
    glBindAttribLocation(g_casProg, 1, "aUV");
    glLinkProgram(g_casProg);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(g_casProg, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(g_casProg);
        g_casProg = 0;
        return false;
    }
    g_casLocTex = glGetUniformLocation(g_casProg, "uTex");
    g_casLocTexel = glGetUniformLocation(g_casProg, "uTexel");
    g_casLocSharp = glGetUniformLocation(g_casProg, "uSharpness");
    if (g_casLocTex >= 0) {
        GLint prevProg = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
        glUseProgram(g_casProg);
        glUniform1i(g_casLocTex, 0);
        glUseProgram(static_cast<GLuint>(prevProg));
    }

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
    glGenTextures(1, &g_casTex);
    glBindTexture(GL_TEXTURE_2D, g_casTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

    g_casReady = (g_casProg != 0 && g_casVbo != 0 && g_casTex != 0);
    return g_casReady;
}

}  // namespace

void applyCasSharpenPass(int screenWidth, int screenHeight, float strength) {
    if (gfxNullActive() || strength <= 0.001f || screenWidth <= 0 ||
        screenHeight <= 0) {
        return;
    }
    if (!ensureCasGl()) {
        return;
    }

    GLint prevProg = 0, prevFbo = 0, prevActiveTex = 0, prevTex = 0;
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

    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);

    guestViewSetHostBinding(true);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, screenWidth, screenHeight);

    const bool sizeChanged = (g_casW != screenWidth || g_casH != screenHeight);
    glBindTexture(GL_TEXTURE_2D, g_casTex);
    if (sizeChanged) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, screenWidth, screenHeight, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        g_casW = screenWidth;
        g_casH = screenHeight;
    }
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, screenWidth, screenHeight);

    glUseProgram(g_casProg);
    if (sizeChanged && g_casLocTexel >= 0) {
        glUniform2f(g_casLocTexel, 1.0f / static_cast<float>(screenWidth),
                    1.0f / static_cast<float>(screenHeight));
    }
    static float s_lastSharp = -1.0f;
    if (sizeChanged || s_lastSharp != strength) {
        if (g_casLocSharp >= 0) glUniform1f(g_casLocSharp, strength);
        s_lastSharp = strength;
    }

    glBindBuffer(GL_ARRAY_BUFFER, g_casVbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16,
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16,
                          reinterpret_cast<const void*>(8));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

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

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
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

void releaseCasSharpenGl() {
    if (g_casVbo != 0) {
        glDeleteBuffers(1, &g_casVbo);
        g_casVbo = 0;
    }
    if (g_casProg != 0) {
        glDeleteProgram(g_casProg);
        g_casProg = 0;
    }
    if (g_casTex != 0) {
        glDeleteTextures(1, &g_casTex);
        g_casTex = 0;
    }
    g_casW = 0;
    g_casH = 0;
    g_casReady = false;
    g_casAttempted = false;
}

}  // namespace rr3
