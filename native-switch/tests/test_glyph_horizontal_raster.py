"""Check the production glyph row scaler against condensed and expanded ink."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


source = Path(__file__).resolve().parents[1] / "source/jni_compat/classes/glyph_vector.cpp"
text = source.read_text(encoding="utf-8")
start = text.index("void blitScaledGlyphRow(")
end = text.index("// Draws `text` as one line", start)
row_scaler = text[start:end]

checks = r"""
int main() {
    const uint8_t src[] = {255, 0, 128, 255};
    uint8_t condensed[4] = {};
    blitScaledGlyphRow(src, 4, condensed, 4, 1.0, 0.5);
    assert(condensed[0] == 0 && condensed[1] == 128);
    assert(condensed[2] == 192 && condensed[3] == 0);

    uint8_t expanded[4] = {};
    blitScaledGlyphRow(src, 2, expanded, 4, 0.0, 2.0);
    assert(expanded[0] == 255 && expanded[1] == 255);
    assert(expanded[2] == 0 && expanded[3] == 0);

    uint8_t clipped[3] = {0, 40, 0};
    blitScaledGlyphRow(src, 1, clipped, 3, -0.25, 0.5);
    assert(clipped[0] == 64 && clipped[1] == 40 && clipped[2] == 0);
    blitScaledGlyphRow(src, 1, clipped, 3, 2.75, 0.5);
    assert(clipped[2] == 64);
}
"""

compiler = os.getenv("CXX") or shutil.which("g++") or shutil.which("clang++")
assert compiler, "a C++ compiler is required"
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    cpp = path / "glyph_scale.cpp"
    executable = path / "glyph_scale.exe"
    cpp.write_text("#include <stdint.h>\n#include <math.h>\n#include <cassert>\n"
                   + row_scaler + checks, encoding="utf-8")
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", str(cpp),
                    "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)

assert "slot->bitmap_left * widthScale" in text
render = text.split("gv_renderToTexture(", 1)[1].split("g_glyphVectorMethods[]", 1)[0]
assert "rasterizeLine(face, fallback," in render
print("PASS: glyph coverage scales with measured width and clips at texture edges")
