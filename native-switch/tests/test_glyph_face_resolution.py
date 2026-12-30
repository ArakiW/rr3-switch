#!/usr/bin/env python3
"""Exercise the production font selector against a clean player's data layout."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


root = Path(__file__).resolve().parents[1]
source = (root / "source/jni_compat/classes/glyph_vector.cpp").read_text(encoding="utf-8")


def section(start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


adapter = r"""
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>

using FT_Face = const std::string*;
using FT_Library = void*;
std::set<std::string> readable;
int opens = 0;
int FT_New_Face(FT_Library, const char* path, int, FT_Face* result) {
    ++opens;
    auto found = readable.find(path);
    *result = found == readable.end() ? nullptr : &*found;
    return *result == nullptr;
}

namespace rr3 {
struct DataStatus { bool looseFallback = false; } status;
bool mounted = true;
bool icon = true;
bool externalDataReady() { return mounted; }
const DataStatus& externalDataStatus() { return status; }
bool gfxIconFontEnabled() { return icon; }
bool resolvePortAssetPath(const char* request, char* path, size_t size) {
    std::string candidate = request;
    if (!readable.count(candidate)) {
        candidate = "sdmc:/switch/rr3-native-rehost/" + candidate.substr(7);
    }
    snprintf(path, size, "%s", candidate.c_str());
    return readable.count(candidate) != 0;
}
}
FT_Face openFace(const char* path, bool allowDepot = true);
FT_Face cjkFace();
"""
checks = r"""
void reset() {
    g_faceCount = 0;
    g_cjkFace = nullptr;
    readable.clear();
    opens = 0;
    rr3::mounted = true;
    rr3::status.looseFallback = false;
    rr3::icon = true;
}

int main() {
    const char* builtin = "romfs:/ui/ConduitITCPro-Bold.otf";
    const char* sidecar = "sdmc:/switch/rr3-native-rehost/ui/ConduitITCPro-Bold.otf";
    const char* volume = "rr3core:/files/.depot/ConduitITCPro-Bold.otf";
    const char* loose = "sdmc:/switch/rr3-native-rehost/data/loose/files/.depot/EurostileLTStd-BoldOblique.otf";

    reset();
    readable.insert({builtin, sidecar, volume});
    assert(*openFaceFor(".depot/ConduitITCPro-Bold.otf", true) == builtin);
    reset();
    readable.insert({sidecar, volume});
    assert(*openFaceFor(".depot/ConduitITCPro-Bold.otf", true) == sidecar);

    reset();
    readable.insert(kCjkFacePath);
    for (const auto& face : kGameFaces) {
        readable.insert(std::string("rr3core:/files/.depot/") + face.file);
    }
    assert(cjkFace() != nullptr);
    for (const auto& face : kGameFaces) {
        FT_Face selected = openFaceFor(face.file, false);
        assert(selected != nullptr && *selected == std::string("rr3core:/files/.depot/") + face.file);
        assert(*selected == facePath(selected));
    }
    assert(g_faceCount == sizeof(kGameFaces) / sizeof(kGameFaces[0]) + 1);
    assert(isArtFace(openFaceFor("r3_symbols.ttf", false)));
    assert(isArtFace(openFaceFor("r3_decals.ttf", false)));
    assert(!isArtFace(openFaceFor("ConduitITCPro-Regular.otf", false)));

    // Systemic dynamic depot lookup: an unknown .otf/.ttf requested by the
    // guest opens directly from rr3core:/files/.depot/ instead of falling back
    // to Conduit.
    const char* dynamicFont = "rr3core:/files/.depot/FutureDLCFont.otf";
    readable.insert(dynamicFont);
    FT_Face dyn = openFaceFor(".depot/FutureDLCFont.otf", false);
    assert(dyn != nullptr && *dyn == dynamicFont);
    assert(openFaceFor(".depot/FutureDLCFont.otf", false) == dyn);

    reset();
    rr3::status.looseFallback = true;
    readable.insert(loose);
    FT_Face exact = openFaceFor("EurostileLTStd-BoldOblique.otf", true);
    assert(exact != nullptr && strcmp(facePath(exact), loose) == 0);
    assert(openFaceFor("EurostileLTStd-BoldOblique.otf", true) == exact && opens == 1);

    reset();
    readable.insert(kCjkFacePath);
    // Art fonts must NEVER silently substitute text/CJK letters when absent.
    assert(openFaceFor("r3_symbols.ttf", false) == nullptr);
    assert(openFaceFor("r3_decals.ttf", false) == nullptr);
    assert(openFaceFor("ConduitITCPro-Bold.otf", true) == cjkFace());
    rr3::icon = false;
    assert(openFaceFor("r3_symbols.ttf", false) == cjkFace());
    // iconfont=0 only affects r3_symbols.ttf; r3_decals.ttf never degrades to text.
    assert(openFaceFor("r3_decals.ttf", false) == nullptr);
}
"""
cpp = "\n".join((
    adapter,
    section("struct FaceChoice {", "Mutex g_glyphMutex;"),
    section("constexpr const char* kArtFaces[] =", "const char* basenameOf("),
    section("const char* basenameOf(", "// (nameContains"),
    section("bool isArtFaceName(", "// Sets the face's pixel size."),
    checks,
))
compiler = os.environ.get("RR3_HOST_CXX") or shutil.which("g++") or shutil.which("clang++")
assert compiler, "the production selector requires a C++ compiler"
with tempfile.TemporaryDirectory(prefix="rr3-font-source-") as directory:
    case = Path(directory) / "test.cpp"
    binary = case.with_suffix(".exe" if os.name == "nt" else "")
    case.write_text(cpp, encoding="utf-8")
    subprocess.run([compiler, "-std=c++20", str(case), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: embedded, sidecar and mounted font precedence, complete cache, loose depot and icon fallback")
