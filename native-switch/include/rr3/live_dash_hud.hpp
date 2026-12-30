#pragma once

#include <GLES2/gl2.h>
#include <cstdint>

namespace rr3 {

// Called from guestViewTracedGlCompressedTexImage2D right after uploading a
// compressed 2D texture mip. Matches active car mod's dash_hud.json FNV-1a
// signature (mip 0 or mip 1) to latch the exact 3D cockpit/steering-wheel GL
// texture handle with zero async-IO race conditions.
void liveDashHudOnCompressedTexImage2D(GLenum target, GLint level,
                                       GLenum internalformat, GLsizei width,
                                       GLsizei height, GLsizei imageSize,
                                       const void* data, GLuint boundTexId);

// Called from guestViewTracedGlDeleteTextures so deleted GL texture handles
// are immediately cleared and never touched again.
void liveDashHudOnDeleteTextures(GLsizei n, const GLuint* textures);

// Called once per frame on the EGL render thread right before eglSwapBuffers.
// At ~20 Hz while in a race, rasterizes real-time speed/RPM/gear/shift-LEDs/lap
// telemetry into the latched 3D dashboard/steering-wheel LCD rect via
// glCompressedTexSubImage2D (levels 0..3).
void liveDashHudTick();

}  // namespace rr3
