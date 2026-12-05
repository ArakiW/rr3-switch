#include "rr3/boot_splash.hpp"

#include "rr3/gfx_backend.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/switch_platform.hpp"

#include <GLES2/gl2.h>
#include <png.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" EGLBoolean __real_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);

namespace rr3 {
namespace {

constexpr const char* kBootSplashPath = "romfs:/ui/splash_arakiw.png";
constexpr const char* kBootSplashLogPath =
    "sdmc:/switch/rr3-native-rehost.guest-view.log";

GLuint g_splashTex = 0;
GLuint g_splashProg = 0;
GLuint g_splashVbo = 0;
bool g_splashReady = false;
bool g_splashAttempted = false;

bool loadPngRgba(const char* path, std::vector<unsigned char>* outPixels,
                 int* outWidth, int* outHeight) {
    if (path == nullptr || outPixels == nullptr || outWidth == nullptr ||
        outHeight == nullptr) {
        return false;
    }
    std::FILE* fp = std::fopen(path, "rb");
    if (fp == nullptr) {
        return false;
    }
    png_byte sig[8] = {0};
    if (std::fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
        std::fclose(fp);
        return false;
    }
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr,
                                             nullptr, nullptr);
    if (png == nullptr) {
        std::fclose(fp);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (info == nullptr) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        std::fclose(fp);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(fp);
        return false;
    }
    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    const png_uint_32 width = png_get_image_width(png, info);
    const png_uint_32 height = png_get_image_height(png, info);
    const png_byte colorType = png_get_color_type(png, info);
    const png_byte bitDepth = png_get_bit_depth(png, info);

    if (width == 0 || height == 0 || width > 4096 || height > 4096) {
        png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(fp);
        return false;
    }
    if (bitDepth == 16) {
        png_set_strip_16(png);
    }
    if (colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(png);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) {
        png_set_expand_gray_1_2_4_to_8(png);
    }
    if (png_get_valid(png, info, PNG_INFO_tRNS)) {
        png_set_tRNS_to_alpha(png);
    }
    if (colorType == PNG_COLOR_TYPE_RGB ||
        colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    png_read_update_info(png, info);

    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    outPixels->resize(rowBytes * static_cast<size_t>(height));
    std::vector<png_bytep> rows(height);
    for (png_uint_32 y = 0; y < height; ++y) {
        rows[y] = outPixels->data() + static_cast<size_t>(y) * rowBytes;
    }
    png_read_image(png, rows.data());
    png_destroy_read_struct(&png, &info, nullptr);
    std::fclose(fp);

    *outWidth = static_cast<int>(width);
    *outHeight = static_cast<int>(height);
    return true;
}

bool ensureSplashResources() {
    if (g_splashReady) {
        return true;
    }
    if (g_splashAttempted || gfxNullActive()) {
        return false;
    }
    g_splashAttempted = true;

    std::vector<unsigned char> rgba;
    int imgW = 0;
    int imgH = 0;
    if (!loadPngRgba(kBootSplashPath, &rgba, &imgW, &imgH)) {
        appendGuestBootLine(kBootSplashLogPath, "boot-splash-skip", 0, 0,
                            "could not decode romfs:/ui/splash_arakiw.png");
        return false;
    }

    GLint prevProg = 0;
    GLint prevTex = 0;
    GLint prevBuf = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevBuf);

    glGenTextures(1, &g_splashTex);
    glBindTexture(GL_TEXTURE_2D, g_splashTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, imgW, imgH, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, rgba.data());

    const GLchar* vsSrc =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUV;\n"
        "varying vec2 vUV;\n"
        "void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const GLchar* fsSrc =
        "precision mediump float;\n"
        "varying vec2 vUV;\n"
        "uniform sampler2D uTex;\n"
        "void main() { gl_FragColor = texture2D(uTex, vUV); }\n";

    const GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    const GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vs, 1, &vsSrc, nullptr);
    glCompileShader(vs);
    glShaderSource(fs, 1, &fsSrc, nullptr);
    glCompileShader(fs);

    g_splashProg = glCreateProgram();
    glAttachShader(g_splashProg, vs);
    glAttachShader(g_splashProg, fs);
    glBindAttribLocation(g_splashProg, 0, "aPos");
    glBindAttribLocation(g_splashProg, 1, "aUV");
    glLinkProgram(g_splashProg);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(g_splashProg, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(g_splashProg);
        g_splashProg = 0;
        glDeleteTextures(1, &g_splashTex);
        g_splashTex = 0;
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevBuf));
        glUseProgram(static_cast<GLuint>(prevProg));
        appendGuestBootLine(kBootSplashLogPath, "boot-splash-fail", 0, 0,
                            "shader program link failed");
        return false;
    }

    static const float kVerts[] = {
        -1.f, -1.f, 0.f, 1.f,
         1.f, -1.f, 1.f, 1.f,
        -1.f,  1.f, 0.f, 0.f,
         1.f,  1.f, 1.f, 0.f,
    };
    glGenBuffers(1, &g_splashVbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_splashVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kVerts), kVerts, GL_STATIC_DRAW);

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevBuf));
    glUseProgram(static_cast<GLuint>(prevProg));

    g_splashReady = (g_splashTex != 0 && g_splashProg != 0 && g_splashVbo != 0);
    if (g_splashReady) {
        char diag[128];
        std::snprintf(diag, sizeof(diag), "loaded %dx%d tex=%u prog=%u",
                      imgW, imgH, g_splashTex, g_splashProg);
        appendGuestBootLine(kBootSplashLogPath, "boot-splash-ready", 0, 0, diag);
    }
    return g_splashReady;
}

struct EarlySplashEglState {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config{};
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    NWindow* window = nullptr;
    bool active = false;
};

EarlySplashEglState g_earlySplashEgl{};

}  // namespace

bool drawBootSplashQuad(int width, int height) {
    if (!ensureSplashResources()) {
        return false;
    }
    GLint prevProg = 0;
    GLint prevTex = 0;
    GLint prevBuf = 0;
    GLint prevFbo = 0;
    GLint prevActiveTex = 0;
    GLint prevVp[4] = {0, 0, 0, 0};
    const GLboolean hadScissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean hadDepth = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean hadBlend = glIsEnabled(GL_BLEND);
    const GLboolean hadCull = glIsEnabled(GL_CULL_FACE);

    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevBuf);
    glGetIntegerv(GL_VIEWPORT, prevVp);

    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glViewport(0, 0, width > 0 ? width : 1280, height > 0 ? height : 720);
    glClearColor(0.05f, 0.05f, 0.07f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(g_splashProg);
    glBindTexture(GL_TEXTURE_2D, g_splashTex);
    const GLint loc = glGetUniformLocation(g_splashProg, "uTex");
    if (loc >= 0) {
        glUniform1i(loc, 0);
    }
    glBindBuffer(GL_ARRAY_BUFFER, g_splashVbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, reinterpret_cast<const void*>(8));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);

    // Restore GL state so guest initialization starts clean.
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glActiveTexture(static_cast<GLenum>(prevActiveTex));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevBuf));
    glUseProgram(static_cast<GLuint>(prevProg));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    if (hadScissor) glEnable(GL_SCISSOR_TEST);
    if (hadDepth) glEnable(GL_DEPTH_TEST);
    if (hadBlend) glEnable(GL_BLEND);
    if (hadCull) glEnable(GL_CULL_FACE);
    while (glGetError() != GL_NO_ERROR) {}
    return true;
}

bool presentBootSplashEgl(EGLDisplay display, EGLSurface surface,
                          int width, int height) {
    if (gfxNullActive() || display == EGL_NO_DISPLAY || surface == EGL_NO_SURFACE) {
        return false;
    }
    // Draw and present twice via __real_eglSwapBuffers so both front/back
    // swapchain buffers carry the tribute splash immediately on screen without
    // advancing the guest frame counter.
    if (!drawBootSplashQuad(width, height)) {
        return false;
    }
    __real_eglSwapBuffers(display, surface);
    drawBootSplashQuad(width, height);
    __real_eglSwapBuffers(display, surface);
    appendGuestBootLine(kBootSplashLogPath, "boot-splash-presented", 0, 0,
                        "ArakiW tribute splash presented");
    return true;
}

bool chooseSwitchEglConfig(EGLDisplay display, EGLConfig* outConfig) {
    if (display == EGL_NO_DISPLAY || outConfig == nullptr) {
        return false;
    }
    rr3::initSwitchPlatform();
    const bool expUltra =
        rr3::switchPlatformSettings().graphicsPreset ==
        rr3::platform::GraphicsPreset::UltraExp;
    rr3::gfxSetExperimentalUltra(expUltra);

    EGLint configCount = 0;
    if (expUltra) {
        EGLint grantedSamples = 0;
        for (EGLint samples : {4, 2}) {
            const EGLint msaaAttributes[] = {
                EGL_RED_SIZE, 8,
                EGL_GREEN_SIZE, 8,
                EGL_BLUE_SIZE, 8,
                EGL_ALPHA_SIZE, 8,
                EGL_DEPTH_SIZE, 24,
                EGL_STENCIL_SIZE, 8,
                EGL_SAMPLE_BUFFERS, 1,
                EGL_SAMPLES, samples,
                EGL_NONE,
            };
            if (eglChooseConfig(display, msaaAttributes, outConfig, 1,
                                &configCount) == EGL_TRUE &&
                configCount > 0) {
                grantedSamples = samples;
                break;
            }
            configCount = 0;
        }
        char diag[96];
        if (configCount > 0) {
            std::snprintf(diag, sizeof(diag),
                          "granted=1 samples=%d count=%d", grantedSamples,
                          configCount);
        } else {
            std::snprintf(diag, sizeof(diag),
                          "granted=0 fallback=1 err=0x%x",
                          static_cast<unsigned>(eglGetError()));
        }
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "view-egl-exp-msaa", 251, 0, diag);
    }
    if (configCount > 0) {
        return true;
    }
    constexpr EGLint configAttributes[] = {
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24,
        EGL_STENCIL_SIZE, 8,
        EGL_NONE,
    };
    return eglChooseConfig(display, configAttributes, outConfig, 1,
                           &configCount) == EGL_TRUE &&
           configCount > 0;
}

bool presentEarlyBootSplash() {
    if (g_earlySplashEgl.active || gfxNullActive() || !gfxSkipFramebufferUi()) {
        return g_earlySplashEgl.active;
    }
    NWindow* window = nwindowGetDefault();
    if (window == nullptr) {
        return false;
    }
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY) {
        return false;
    }
    EGLint major = 0;
    EGLint minor = 0;
    if (eglInitialize(display, &major, &minor) != EGL_TRUE) {
        eglTerminate(display);
        return false;
    }
    EGLConfig config{};
    if (!chooseSwitchEglConfig(display, &config)) {
        eglTerminate(display);
        return false;
    }
    configureBootWindowSurface(window, false);
    EGLSurface surface = eglCreateWindowSurface(display, config, window, nullptr);
    if (surface == EGL_NO_SURFACE) {
        eglTerminate(display);
        return false;
    }
    constexpr EGLint contextAttributes[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE,
    };
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT,
                                          contextAttributes);
    if (context == EGL_NO_CONTEXT) {
        eglDestroySurface(display, surface);
        eglTerminate(display);
        return false;
    }
    if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE) {
        eglDestroyContext(display, context);
        eglDestroySurface(display, surface);
        eglTerminate(display);
        return false;
    }
    if (!presentBootSplashEgl(display, surface, gfxRealSurfaceWidth(),
                              gfxRealSurfaceHeight())) {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display, context);
        eglDestroySurface(display, surface);
        eglTerminate(display);
        return false;
    }
    g_earlySplashEgl.display = display;
    g_earlySplashEgl.config = config;
    g_earlySplashEgl.surface = surface;
    g_earlySplashEgl.context = context;
    g_earlySplashEgl.window = window;
    g_earlySplashEgl.active = true;
    return true;
}

bool adoptEarlyBootSplashEgl(NWindow* window, EGLDisplay* outDisplay,
                             EGLConfig* outConfig, EGLSurface* outSurface,
                             EGLContext* outContext) {
    if (!g_earlySplashEgl.active || window == nullptr ||
        window != g_earlySplashEgl.window ||
        g_earlySplashEgl.display == EGL_NO_DISPLAY ||
        g_earlySplashEgl.surface == EGL_NO_SURFACE ||
        g_earlySplashEgl.context == EGL_NO_CONTEXT) {
        return false;
    }
    if (eglMakeCurrent(g_earlySplashEgl.display, g_earlySplashEgl.surface,
                       g_earlySplashEgl.surface,
                       g_earlySplashEgl.context) != EGL_TRUE) {
        releaseEarlyBootSplashEgl();
        return false;
    }
    configureBootWindowSurface(window, true);
    if (outDisplay != nullptr) *outDisplay = g_earlySplashEgl.display;
    if (outConfig != nullptr) *outConfig = g_earlySplashEgl.config;
    if (outSurface != nullptr) *outSurface = g_earlySplashEgl.surface;
    if (outContext != nullptr) *outContext = g_earlySplashEgl.context;
    g_earlySplashEgl = {};
    return true;
}

void releaseEarlyBootSplashEgl() {
    if (!g_earlySplashEgl.active) {
        return;
    }
    releaseBootSplashGl();
    if (g_earlySplashEgl.display != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_earlySplashEgl.display, EGL_NO_SURFACE,
                       EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_earlySplashEgl.context != EGL_NO_CONTEXT) {
            eglDestroyContext(g_earlySplashEgl.display,
                              g_earlySplashEgl.context);
        }
        if (g_earlySplashEgl.surface != EGL_NO_SURFACE) {
            eglDestroySurface(g_earlySplashEgl.display,
                              g_earlySplashEgl.surface);
        }
        eglTerminate(g_earlySplashEgl.display);
    }
    g_earlySplashEgl = {};
}

void releaseBootSplashGl() {
    if (g_splashVbo != 0) {
        glDeleteBuffers(1, &g_splashVbo);
        g_splashVbo = 0;
    }
    if (g_splashProg != 0) {
        glDeleteProgram(g_splashProg);
        g_splashProg = 0;
    }
    if (g_splashTex != 0) {
        glDeleteTextures(1, &g_splashTex);
        g_splashTex = 0;
    }
    g_splashReady = false;
}

}  // namespace rr3
