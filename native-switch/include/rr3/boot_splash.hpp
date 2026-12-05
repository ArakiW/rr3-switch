#pragma once

#include <switch.h>
#include <EGL/egl.h>

namespace rr3 {

// Chooses an EGLConfig on `display`, requesting 4x MSAA first when the
// experimental Ultra+ preset is active and falling back to non-MSAA config.
bool chooseSwitchEglConfig(EGLDisplay display, EGLConfig* outConfig);

// Initializes the switch platform & configures NWindow surface dimensions from
// docked state / rr3-screen.txt, updating gfxRealSurfaceWidth/Height.
void configureBootWindowSurface(NWindow* window, bool logDimensions);

// Draws the bundled tribute splash screen ("romfs:/ui/splash_arakiw.png")
// onto the active EGL window surface and swaps buffers via __real_eglSwapBuffers
// so the guest frame counter stays at 0 and the player sees the artwork
// immediately during startup initialization. Restores GL state afterwards.
bool presentBootSplashEgl(EGLDisplay display, EGLSurface surface,
                          int width, int height);

// Initializes a persistent early Mesa EGL window surface and context right after
// romfs mount (before external data, native UI, ELF linking, or JNI init) and
// presents the ArakiW boot splash in < 1s. Kept alive until adopted by
// runGuestViewProbe or torn down by releaseEarlyBootSplashEgl().
bool presentEarlyBootSplash();

// Adopts the already-current early EGL (display, config, surface, context) for
// `window` in runGuestViewProbe(). Returns true if adopted cleanly.
bool adoptEarlyBootSplashEgl(NWindow* window, EGLDisplay* outDisplay,
                             EGLConfig* outConfig, EGLSurface* outSurface,
                             EGLContext* outContext);

// Tears down any un-adopted early EGL resources on early startup failure.
void releaseEarlyBootSplashEgl();

// Draws the cached splash texture onto the currently bound default framebuffer
// (without swapping) while the guest has not yet emitted its first draw call.
bool drawBootSplashQuad(int width, int height);

// Releases temporary GL resources created for the boot splash once the guest
// has rendered its first frame (or on EGL teardown).
void releaseBootSplashGl();

}  // namespace rr3
