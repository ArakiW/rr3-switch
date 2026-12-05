#pragma once

namespace rr3 {

// Applies a single-pass AMD FidelityFX CAS (5-tap Contrast-Adaptive Sharpening)
// filter to the default framebuffer (FBO 0) before the Switch overlay and
// eglSwapBuffers. strength is in (0.0, 1.0]; <= 0 is a no-op.
void applyCasSharpenPass(int screenWidth, int screenHeight, float strength);

// Releases GL resources allocated by applyCasSharpenPass.
void releaseCasSharpenGl();

}  // namespace rr3
