// com.firemint.realracing.GlyphVector -- the guest's paragraph-text class.
//
// The contract (every signature, every field, and the guest address that
// proves it) is in glyph_vector.h. This file is the C++ that stands in for
// the Android runtime the guest would normally have:
//
//     android.graphics.Paint        -> the FreeType face and its metrics
//     android.text.StaticLayout     -> the word wrap, the alignment, the lines
//     android.graphics.Bitmap       -> the 8-bit coverage raster
//     android.opengl.GLUtils        -> the GL texture upload
//
// WHY THE LAYOUT IS DONE HERE AND NOT IN JAVA
// -----------------------------------------
// There is no JVM on this port, so the guest's Android build -- which runs
// GlyphVector as ART bytecode -- cannot run it. The guest's native side calls
// the class through JNI and reads the ten fields back, so the port has to
// answer those calls with the same values the Java would have produced.
//
// The numbers follow GlyphVector.java from the guest APK
// (reverse/java/sources/com/firemint/realracing/GlyphVector.java):
//   * init()           -> the ink box of the whole string, one line.
//   * initWithParagraph()
//                      -> a word-wrapped layout, ALIGN_NORMAL / ALIGN_OPPOSITE
//                         / ALIGN_CENTER, the line count, and the ink union.
//   * createTexture()  -> a power-of-two GL texture holding the raster.
//   * renderToTexture()-> the same text re-rendered into a texture the guest
//                         already owns.
//
// WHAT IS MEASURED AND WHAT IS APPROXIMATED
// -----------------------------------------
// MEASURED: the JNI signatures, the ten fields, the order the guest reads
// them in, the fact that the paragraph is a word-wrapped layout with three
// alignments, and the fact that createTexture() produces a POT GL texture and
// renderToTexture() produces an ALPHA_8 sub-image.
//
// APPROXIMATED: Android's exact line-box arithmetic. The port uses the
// FreeType face's ascender/descender, rounded up, as the ascent and descent,
// and a line box of ascent+descent. Android rounds the same values and adds
// the face's leading, which FreeType reports as (height - ascender +
// descender); the difference is at most one pixel per line.
//
// The BREAK POINTS are the ones Android's StaticLayout makes: UAX #14, as
// implemented by ICU's line break iterator. A run of Han, kana or Hangul
// breaks BETWEEN ITS CHARACTERS, because those scripts have no spaces; a
// Latin word does not break inside; a line may not start with closing
// punctuation and may not end with opening punctuation. The breaker lives in
// rr3/glyph_wrap.hpp, so the port and the host self-test run the same code.
//
// NOT IMPLEMENTED: the ellipsis variants. breakStyle 3/4/5 (truncate head /
// tail / middle) and 6 (word wrap + truncate) clip the text at the height
// limit instead of adding an ellipsis, because an ellipsis would need
// Android's exact glyph metrics to land in the right place.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <GLES2/gl2.h>

#include "../../eap_port/platform_adapter.h"
#include "../../eap_port/trace_adapter.h"
#include "../../../include/rr3/guest_view_trace.hpp"
#include "../../../include/rr3/gfx_backend.hpp"
#include "../../../include/rr3/gfx_text_probe.hpp"
#include "../../../include/rr3/glyph_wrap.hpp"
#include "../../../include/rr3/guest_filesystem.hpp"
#include "../../../include/rr3/switch_platform.hpp"
#include "../jni.h"
#include "../jni_internals.h"
#include "glyph_vector.h"

// The bridge's exported accessors (see rr3/glyph_vector.h) are declared in
// glyph_vector.h: glyphClassName, glyphStringText and glyphFontRequest.

// The Class the ManagedMethod table refers to. Declared before the table so
// the table can take its address; only the address matters, so the static
// initialisation order is not a problem.
extern Class ClassGlyphVector;

namespace glyphvector {
namespace {

// ---------------------------------------------------------------------------
// The typeface
// ---------------------------------------------------------------------------
//
// The faces the port can offer, in the order it prefers them.
struct FaceChoice {
    const char* file;   // the basename the guest asks for
    const char* romfs;  // the face inside the NRO
};

// THE GAME'S OWN FACES, BY EXACT NAME.
//
// The old table matched by SUBSTRING, which is what broke it: the needle
// "EurostileLTStd" matches "EurostileLTStd-Demi.otf" AND
// "EurostileLTStd.otf", and the table sent every one of them to
// EurostileLTStd-Bold.otf. So the game's REGULAR weight was drawn bold, its
// Demi was drawn bold, and its Ex2 was drawn bold. "ConduitITCPro" had the
// same problem the other way: ConduitITCPro-ExtraBold.otf was drawn as
// ConduitITCPro-Regular.otf.
//
// An exact name match cannot do that, and it is also what the guest asked
// for: the guest's Java measures the UI text with the face it names, so the
// port has to measure it with the same face or the laid-out paragraph is
// not the paragraph the guest asked for.
//
constexpr FaceChoice kGameFaces[] = {
    {"ConduitITCPro-Regular.otf", "romfs:/ui/ConduitITCPro-Regular.otf"},
    {"ConduitITCPro-Bold.otf", "romfs:/ui/ConduitITCPro-Bold.otf"},
    {"ConduitITCPro-Medium.otf", "romfs:/ui/ConduitITCPro-Medium.otf"},
    {"ConduitITCPro-ExtraBold.otf", "romfs:/ui/ConduitITCPro-ExtraBold.otf"},
    {"EurostileLTStd.otf", "romfs:/ui/EurostileLTStd.otf"},
    {"EurostileLTStd-Bold.otf", "romfs:/ui/EurostileLTStd-Bold.otf"},
    {"EurostileLTStd-BoldEx2.otf", "romfs:/ui/EurostileLTStd-BoldEx2.otf"},
    {"EurostileLTStd-BoldOblique.otf",
     "romfs:/ui/EurostileLTStd-BoldOblique.otf"},
    {"EurostileLTStd-Demi.otf", "romfs:/ui/EurostileLTStd-Demi.otf"},
    {"EurostileLTStd-DemiOblique.otf",
     "romfs:/ui/EurostileLTStd-DemiOblique.otf"},
    {"EurostileLTStd-Ex2.otf", "romfs:/ui/EurostileLTStd-Ex2.otf"},
    {"HelveticaNeueBold.ttf", "romfs:/ui/HelveticaNeueBold.ttf"},
    {"LCD.ttf", "romfs:/ui/LCD.ttf"},
    {"minion_pro_italic.otf", "romfs:/ui/minion_pro_italic.otf"},
    {"myriadp0.otf", "romfs:/ui/myriadp0.otf"},
    // THE GAME'S ICON AND DECAL ART FONTS.  Both are opened as themselves
    // (never silently substituted with Latin text faces).
    {"r3_symbols.ttf", "romfs:/ui/r3_symbols.ttf"},
    {"r3_decals.ttf", "romfs:/ui/r3_decals.ttf"},
};

// A slot for every exact game face plus the embedded CJK fallback and room
// for any dynamically discovered depot font.  The cache avoids resolving a
// face on every GlyphVector reused at a different size.
constexpr size_t kFaceSlots = sizeof(kGameFaces) / sizeof(kGameFaces[0]) + 8;
struct FaceSlot {
    FT_Face face;
    unsigned char* memBuf;
    char request[96];
    char path[128];
};

FT_Library g_library = nullptr;
FaceSlot g_faces[kFaceSlots];
size_t g_faceCount = 0;
FT_Face g_cjkFace = nullptr;
unsigned char* g_cjkMemBuf = nullptr;

// Load font file into RAM once so FreeType never issues hundreds of random
// small fseek()+fread() calls directly into LZ4-compressed romfs:/ blocks.
bool openFaceMemoryBacked(const char* path, FT_Face* outFace, unsigned char** outBuf) {
    if (path == nullptr || outFace == nullptr) return false;
    *outFace = nullptr;
    if (outBuf != nullptr) *outBuf = nullptr;
#ifdef __SWITCH__
    std::FILE* fp = std::fopen(path, "rb");
    if (fp != nullptr) {
        if (std::fseek(fp, 0, SEEK_END) == 0) {
            const long sz = std::ftell(fp);
            if (sz > 0 && sz <= 32 * 1024 * 1024 && std::fseek(fp, 0, SEEK_SET) == 0) {
                unsigned char* buf = static_cast<unsigned char*>(std::malloc(static_cast<size_t>(sz)));
                if (buf != nullptr) {
                    size_t done = 0;
                    const size_t total = static_cast<size_t>(sz);
                    while (done < total) {
                        const size_t want = (total - done > 512u * 1024u) ? (512u * 1024u) : (total - done);
                        const size_t got = std::fread(buf + done, 1, want, fp);
                        if (got == 0) break;
                        done += got;
                    }
                    std::fclose(fp);
                    if (done == total &&
                        FT_New_Memory_Face(g_library, buf, static_cast<FT_Long>(total), 0, outFace) == 0 &&
                        *outFace != nullptr) {
                        if (outBuf != nullptr) *outBuf = buf;
                        return true;
                    }
                    std::free(buf);
                    *outFace = nullptr;
                    return false;
                }
            }
        }
        std::fclose(fp);
    }
#endif
    return FT_New_Face(g_library, path, 0, outFace) == 0 && *outFace != nullptr;
}

// FreeType faces are not thread-safe. One lock covers faces and rasterization.
Mutex g_glyphMutex;

// THE FACES THAT ARE NOT TEXT.
//
// r3_decals.ttf is the game's decal font. Measured from the file: upem
// 2048, ascent 2.75 em. The guest has not asked for it in any run that has
// been measured, so the port draws it with a text face if it ever does.
//
// r3_symbols.ttf is NOT in this list any more, and that is a measured
// change (2026-11-02).
//
// MEASURED FROM THE GUEST'S OWN LOG: the guest asks for r3_symbols.ttf
// EIGHTEEN TIMES PER RUN, and EVERY ONE OF THEM IS A ONE-CHARACTER DRAW.
// The characters are not letters -- they are the game's icon art.  The
// font rendered to a sheet (build/symbol_font_sheet.png) says:
//
//     U+0029  a trophy            U+0033  a plus sign
//     U+002C  a stack of cash     U+0034  a car
//     U+0031  the game's logo     U+010E  a house with a car
//     U+0111  the game's logo     U+0056  a shock absorber
//     U+00CB  a wide coin bar     U+007B  braces
//
// The measured codepoints, with the size the guest asked for:
//
//     U+0031  175 and 122 px      U+00CB  17 px
//     U+0030   87 px              U+00C9  52 and 35 px
//     U+0038   52 px              U+00C7  35 px
//     U+0039   35 px              U+010E  35 px
//     U+0056  105 px              U+00BD  52 px
//     U+0068   52 px              U+0069  52 px
//     U+006A   35 px              U+007B, U+007C, U+007D  35 px
//
// SO THE PORT WAS DRAWING EVERY ICON AS A LATIN LETTER: U+00CB came out
// as a K with an accent, U+0111 as a d with a stroke, U+0056 as a V.  That
// is the "the UI is missing characters" the user reported, and it was also
// a SIZE error: the icon art is 1.00..6.22 em wide and the letter it was
// replaced with is 0.21..0.52 em, so every icon was 2.3x..5.8x too small.
//
// THERE IS NO PARAGRAPH IN THIS FONT.  An earlier note here claimed the
// guest laid out a whole English paragraph with it -- the tips screen's
// "If you want to race in the real world, try your local track." -- and
// that the port therefore drew the text 2.048x too big.  That was WRONG,
// and the log says so: the tips paragraph is laid out with
// ConduitITCPro-Medium.otf at 140 px, opened 1:1, and all 2,812 text draws
// of a run use a text face with NO substitution at all.  The 2.048 was
// upem 2048 against upem 1000, which says nothing about the size of a
// paragraph that is measured with a 1000-upem face.  The window of log
// lines that produced the wrong claim was six lines long and ran into the
// NEXT request.
//
// LCD.ttf is NOT in this list, even though its upem is 2048 too: it is the
// game's display face for the HUD's digits, and its digit advances 0.71 em
// with an ink box 0.62 x 1.00 em. It is used as it is.
// Art/symbol fonts whose codepoints map to vector icons or vehicle livery
// vinyls rather than Latin/CJK prose.  They are opened as themselves (never
// replaced with Conduit/CJK letters), and missing codepoints in them must
// never fall back to CJK/shared text fonts.
constexpr const char* kArtFaces[] = {
    "r3_symbols.ttf",
    "r3_decals.ttf",
};

// Kept empty: no RR3 depot font is blacklisted into text substitution.
constexpr const char* const* kNonTextFaces = nullptr;

const char* basenameOf(const char* path) {
    if (path == nullptr) {
        return "";
    }
    const char* last = path;
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p == '/' || *p == '\\') {
            last = p + 1;
        }
    }
    return last;
}

// (nameContains used to live here. It matched by SUBSTRING, which is what
// sent "EurostileLTStd.otf" to the BOLD face: the exact-name table in
// kGameFaces replaced it, and a substring match is exactly the thing that
// must not decide which typeface a paragraph is measured with.)

// The face the port draws the text with.
//
// MEASURED from the game's own file (analysis/rr3-ui-source/files/.depot/
// r3_symbols.ttf, which is the copy the guest really maps at
// rr3core:/files/.depot/r3_symbols.ttf, 125,764 bytes):
//
//   head.unitsPerEm = 2048
//   hhea.ascender  = 5628   = 2.748 em     (a real text face is 0.75..1.0 em)
//   hhea.descender = 0
//   glyph '1'      = ink 1.96 x 2.78 em, advance 2.055 em
//   glyph '0'      = ink 2.29 x 2.28 em, advance 2.383 em
//
// So r3_symbols.ttf is the game's ICON font: its ASCII slots hold pictures,
// not letters, and that is exactly how the game uses it -- eighteen
// one-character icon draws per run (see kNonTextFaces).
//
// THE PORT DRAWS TEXT with the game's real Latin UI face, which ships in the
// NRO's romfs (ConduitITCPro is RR3's UI typeface), and falls back to the
// CJK face for the codepoints the Latin face does not have -- which is every
// Chinese one, and the port's UI is Chinese.
//
// The romfs faces are also the port's established convention: native_ui.cpp
// has always used exactly these files.
FT_Face openFace(const char* romfsPath, bool allowDepot = true);
FT_Face cjkFace();

// True when `base` is one of RR3's vector art/icon/decal faces.
bool isArtFaceName(const char* base) {
    if (base == nullptr) {
        return false;
    }
    for (const char* name : kArtFaces) {
        if (strcmp(base, name) == 0) {
            return true;
        }
    }
    return false;
}

bool isNonTextFace(const char* base) {
    return isArtFaceName(base);
}

bool hasFontExtension(const char* base) {
    if (base == nullptr) {
        return false;
    }
    const size_t len = strlen(base);
    if (len < 5) {
        return false;
    }
    const char* ext = base + (len - 4);
    auto eqCi = [](const char* a, const char* b) {
        for (int i = 0; i < 4; ++i) {
            char ca = a[i];
            char cb = b[i];
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    };
    return eqCi(ext, ".ttf") || eqCi(ext, ".otf");
}

// The game's ICON and DECAL art fonts.  r3_symbols.ttf is opened as itself,
// unless "iconfont=0" in rr3-gfx.conf puts the old behaviour back for an A/B.
// r3_decals.ttf is ALWAYS opened as itself (never replaced with Latin letters).
constexpr const char* kIconFaceFile = "r3_symbols.ttf";
constexpr const char* kDecalFaceFile = "r3_decals.ttf";

// The face the port draws with, for a face the guest asked for.
//
// THE ORDER MATTERS:
//   1. the game's own face, by EXACT name in kGameFaces -- the one the guest
//      measured its layout with;
//   2. dynamic depot lookup for any other *.ttf / *.otf requested by the guest
//      (romfs:/ui/<base> -> sidecar ui/<base> -> rr3core:/files/.depot/<base>);
//   3. the Conduit pair, in the requested weight, for genuinely absent text
//      faces only (NEVER for art/icon/decal faces).
FT_Face openFaceFor(const char* requestedPath, bool bold) {
    const char* base = basenameOf(requestedPath);
    for (const FaceChoice& choice : kGameFaces) {
        if (strcmp(base, choice.file) != 0) {
            continue;
        }
        if (strcmp(choice.file, kIconFaceFile) == 0 && !rr3::gfxIconFontEnabled()) {
            // "iconfont=0": draw the icon font's characters with a text face,
            // which is what the port did before the icon font was opened as
            // itself.  The icons then come out as Latin letters.
            break;
        }
        FT_Face face = openFace(choice.romfs);
        if (face != nullptr || strcmp(choice.file, kIconFaceFile) == 0 ||
            strcmp(choice.file, kDecalFaceFile) == 0) {
            return face;
        }
        break;
    }
    if (base[0] != '\0' && hasFontExtension(base)) {
        char dynamicRomfs[96]{};
        const int written =
            snprintf(dynamicRomfs, sizeof(dynamicRomfs), "romfs:/ui/%s", base);
        if (written > 0 && static_cast<size_t>(written) < sizeof(dynamicRomfs)) {
            FT_Face dyn = openFace(dynamicRomfs);
            if (dyn != nullptr) {
                return dyn;
            }
        }
    }
    FT_Face face = openFace(bold ? "romfs:/ui/ConduitITCPro-Bold.otf"
                                  : "romfs:/ui/ConduitITCPro-Regular.otf");
    return face != nullptr ? face : cjkFace();
}

FT_Face openFace(const char* romfsPath, bool allowDepot) {
    for (size_t i = 0; i < g_faceCount; ++i) {
        if (strcmp(g_faces[i].request, romfsPath) == 0) {
            return g_faces[i].face;
        }
    }
    if (g_faceCount >= kFaceSlots) {
        return nullptr;
    }
    char path[sizeof(FaceSlot::path)]{};
    FT_Face face = nullptr;
    unsigned char* memBuf = nullptr;
    bool opened = rr3::resolvePortAssetPath(romfsPath, path, sizeof(path)) &&
                  openFaceMemoryBacked(path, &face, &memBuf);
    if (!opened && allowDepot && rr3::externalDataReady()) {
        // A clean NRO already mounts the user's original fonts in its core
        // data volume (or the equivalent loose depot layout).
        const char* depot = rr3::externalDataStatus().looseFallback
            ? "sdmc:/switch/rr3-native-rehost/data/loose/files/.depot"
            : "rr3core:/files/.depot";
        const int written = snprintf(path, sizeof(path), "%s/%s", depot, basenameOf(romfsPath));
        opened = written > 0 && static_cast<size_t>(written) < sizeof(path) &&
                 openFaceMemoryBacked(path, &face, &memBuf);
    }
    if (!opened) {
        return nullptr;
    }
    FaceSlot& slot = g_faces[g_faceCount];
    slot.face = face;
    slot.memBuf = memBuf;
    snprintf(slot.request, sizeof(slot.request), "%s", romfsPath);
    snprintf(slot.path, sizeof(slot.path), "%s", path);
    ++g_faceCount;
    return face;
}

bool isArtFace(FT_Face face) {
    if (face == nullptr) {
        return false;
    }
    for (size_t i = 0; i < g_faceCount; ++i) {
        if (g_faces[i].face == face) {
            return isArtFaceName(basenameOf(g_faces[i].request));
        }
    }
    return false;
}

// The romfs path of a face that is already open, or "" when it is not one
// of ours.
//
// THIS IS WHAT MAKES THE LOG HONEST. The old log line printed the path the
// GUEST ASKED FOR together with the metrics of the face the port ACTUALLY
// opened, and its openErr was a literal 0. So a line read
//
//     face=sdmc:/.../r3_symbols.ttf openErr=0 size=175.0 upem=1000
//
// and every reader -- including this project -- concluded that the symbol
// font was a 1000-upem text face with 653 glyphs. It was not: the port was
// drawing ConduitITCPro-Regular and calling it by the symbol font's name.
//
// The face's real identity is now reported next to the request.
const char* facePath(FT_Face face) {
    if (face == nullptr) {
        return "";
    }
    for (size_t i = 0; i < g_faceCount; ++i) {
        if (g_faces[i].face == face) {
            return g_faces[i].path;
        }
    }
    return "";
}

// The Chinese face, opened on demand. It is a big file, so it is only
// touched when the Latin face has no glyph for a codepoint.
constexpr const char* kCjkSdFacePath = "sdmc:/switch/rr3-native-rehost/ui/NotoSansCJKsc-RR3Bootstrap.otf";
constexpr const char* kCjkFacePath = "romfs:/ui/NotoSansCJKsc-RR3Bootstrap.otf";

FT_Face cjkFace() {
    if (g_cjkFace == nullptr) {
        // Prefer SD-card hotfix full 44,810-glyph Noto CJK font (so v0.43.0-v0.43.4 Hotfix ZIP
        // upgraders also receive complete zh_tw/ja coverage without redownloading Base.nsp).
        if (!openFaceMemoryBacked(kCjkSdFacePath, &g_cjkFace, &g_cjkMemBuf)) {
            g_cjkFace = nullptr;
            g_cjkFace = openFace(kCjkFacePath, false);
        }
    }
    return g_cjkFace;
}

// Sets the face's pixel size. FT_Set_Pixel_Sizes is refused by a face with
// no scaled strike, and FT_Set_Char_Size is the fallback for those.
// Cached per face so repeated calls at the same pixel size avoid redundant
// FreeType size recomputation.
struct FaceSizeEntry {
    FT_Face face;
    FT_UInt pixels;
    FT_Error lastError;
};
constexpr size_t kFaceSizeSlots = 48;
FaceSizeEntry g_faceSizes[kFaceSizeSlots]{};
size_t g_faceSizeCount = 0;

FT_Error sizeFace(FT_Face face, float sizePx) {
    if (face == nullptr) {
        return 1;
    }
    const FT_UInt pixels = static_cast<FT_UInt>(sizePx + 0.5f);
    for (size_t i = 0; i < g_faceSizeCount; ++i) {
        if (g_faceSizes[i].face == face) {
            if (g_faceSizes[i].pixels == pixels && g_faceSizes[i].lastError == 0) {
                return 0;
            }
            FT_Error error = FT_Set_Pixel_Sizes(face, 0, pixels);
            if (error != 0) {
                error = FT_Set_Char_Size(face, 0, pixels * 64, 72, 72);
            }
            g_faceSizes[i].pixels = pixels;
            g_faceSizes[i].lastError = error;
            return error;
        }
    }
    FT_Error error = FT_Set_Pixel_Sizes(face, 0, pixels);
    if (error != 0) {
        error = FT_Set_Char_Size(face, 0, pixels * 64, 72, 72);
    }
    if (g_faceSizeCount < kFaceSizeSlots) {
        g_faceSizes[g_faceSizeCount++] = {face, pixels, error};
    }
    return error;
}

// ---------------------------------------------------------------------------
// Nintendo Switch OS Shared Font fallback (pl:u)
// ---------------------------------------------------------------------------
// NotoSansCJKsc-RR3Bootstrap.otf only ships ~7,540 GB2312 glyphs. Any Hanzi
// outside GB2312, Traditional Chinese, Japanese, Korean, Cyrillic, Greek,
// extended Latin, or UI symbol would otherwise fall through to glyph index 0
// (.notdef) and vanish. Horizon OS maps its built-in shared fonts into memory
// via pl:u, so opening them lazily via FT_New_Memory_Face on a glyph miss adds
// zero NRO size and zero boot I/O while providing full Unicode coverage on
// both real hardware and emulators.
constexpr PlSharedFontType kSharedFontOrder[] = {
    PlSharedFontType_ChineseSimplified,
    PlSharedFontType_ExtChineseSimplified,
    PlSharedFontType_Standard,
    PlSharedFontType_ChineseTraditional,
    PlSharedFontType_KO,
    PlSharedFontType_NintendoExt,
};
constexpr size_t kSharedFontCount =
    sizeof(kSharedFontOrder) / sizeof(kSharedFontOrder[0]);

struct SharedFontSlot {
    PlFontData data;
    bool hasData;
    bool triedFace;
    bool verifiedRam;
    FT_Face face;
};

bool verifySharedRamFace(FT_Face face, PlSharedFontType type) {
    if (face == nullptr || face->num_glyphs < 3000) {
        return false;
    }
    uint32_t probeCp = 0x4E2Du;  // '中'
    bool requireCenter = true;
    if (type == PlSharedFontType_Standard) {
        probeCp = 0x0041u;  // 'A'
        requireCenter = false;
    } else if (type == PlSharedFontType_ExtChineseSimplified) {
        probeCp = 0x3400u;
        requireCenter = false;
    } else if (type == PlSharedFontType_KO) {
        probeCp = 0xAC00u;  // '가'
        requireCenter = false;
    } else if (type == PlSharedFontType_NintendoExt) {
        return false;  // Symbol-only font; never preempt text faces
    }
    const FT_UInt gi = FT_Get_Char_Index(face, probeCp);
    if (gi == 0) {
        return false;
    }
    if (FT_Set_Pixel_Sizes(face, 0, 20) != 0 ||
        FT_Load_Glyph(face, gi, FT_LOAD_RENDER) != 0) {
        return false;
    }
    const FT_Bitmap& bm = face->glyph->bitmap;
    if (bm.buffer == nullptr || bm.width < 6 || bm.rows < 6) {
        return false;
    }
    const int pitch = bm.pitch >= 0 ? bm.pitch : -bm.pitch;
    unsigned nonZero = 0;
    for (unsigned r = 0; r < bm.rows; ++r) {
        const uint8_t* row = bm.buffer + r * pitch;
        for (unsigned c = 0; c < bm.width; ++c) {
            if (row[c] > 32) ++nonZero;
        }
    }
    if (nonZero < 12) {
        return false;
    }
    if (requireCenter) {
        const uint8_t center =
            bm.buffer[(bm.rows / 2) * pitch + (bm.width / 2)];
        if (center < 48) {
            return false;
        }
    }
    return true;
}

bool g_sharedFontsProbed = false;
SharedFontSlot g_sharedFonts[kSharedFontCount]{};

void probeSharedFontDataLocked() {
    if (g_sharedFontsProbed) {
        return;
    }
    g_sharedFontsProbed = true;
    if (R_FAILED(plInitialize(PlServiceType_User))) {
        return;
    }
    size_t loaded = 0;
    for (size_t i = 0; i < kSharedFontCount; ++i) {
        PlFontData fontData{};
        if (R_SUCCEEDED(plGetSharedFontByType(&fontData, kSharedFontOrder[i])) &&
            fontData.address != nullptr && fontData.size > 0) {
            g_sharedFonts[i].data = fontData;
            g_sharedFonts[i].hasData = true;
            ++loaded;
        }
    }
    char details[128];
    snprintf(details, sizeof(details), "pl_shared_fonts_available=%u/%u",
             static_cast<unsigned>(loaded),
             static_cast<unsigned>(kSharedFontCount));
    rr3::guestViewWideLog("glyph-shared-fonts", 0, 0, details);
}

FT_Face sharedFontFace(size_t index) {
    if (index >= kSharedFontCount || g_library == nullptr) {
        return nullptr;
    }
    SharedFontSlot& slot = g_sharedFonts[index];
    if (!slot.hasData) {
        return nullptr;
    }
    if (!slot.triedFace) {
        slot.triedFace = true;
        FT_Face face = nullptr;
        if (FT_New_Memory_Face(
                g_library,
                static_cast<const FT_Byte*>(slot.data.address),
                static_cast<FT_Long>(slot.data.size), 0, &face) == 0 &&
            face != nullptr) {
            slot.face = face;
            slot.verifiedRam = verifySharedRamFace(face, kSharedFontOrder[index]);
        }
    }
    return slot.face;
}

FT_Face verifiedSharedFontFace(size_t index) {
    FT_Face f = sharedFontFace(index);
    if (f == nullptr || index >= kSharedFontCount || !g_sharedFonts[index].verifiedRam) {
        return nullptr;
    }
    return f;
}

// Zero-width formatting / control codepoints that must never fall through to
// .notdef (RR3 strings contain U+2060 Word Joiner e.g. "R\u2060$", BOM, etc.).
bool isZeroWidthCodepoint(uint32_t cp) {
    if (cp < 0x20u && cp != '\t') {
        return true;
    }
    if (cp == 0x00ADu || cp == 0x2060u || cp == 0xFEFFu ||
        cp == 0xFE0Eu || cp == 0xFE0Fu) {
        return true;
    }
    if ((cp >= 0x200Bu && cp <= 0x200Fu) ||
        (cp >= 0x202Au && cp <= 0x202Eu) ||
        (cp >= 0x2061u && cp <= 0x2064u) ||
        (cp >= 0x2066u && cp <= 0x2069u)) {
        return true;
    }
    return false;
}

// Exotic Unicode space width in em fractions when a font lacks the glyph
// (RR3 strings use U+2006 six-per-em space, U+00A0 NBSP, U+202F narrow NBSP).
// Returns 0.f if the codepoint is not an exotic space.
float exoticSpaceEmFactor(uint32_t cp) {
    switch (cp) {
        case 0x00A0u: return 0.25f;   // NO-BREAK SPACE
        case 0x2000u:
        case 0x2002u: return 0.50f;   // EN QUAD / EN SPACE
        case 0x2001u:
        case 0x2003u:
        case 0x3000u: return 1.00f;   // EM QUAD / EM SPACE / IDEOGRAPHIC SPACE
        case 0x2004u: return 0.333f;  // THREE-PER-EM SPACE
        case 0x2005u: return 0.25f;   // FOUR-PER-EM SPACE
        case 0x2006u: return 0.167f;  // SIX-PER-EM SPACE
        case 0x2007u: return 0.50f;   // FIGURE SPACE
        case 0x2008u:
        case 0x2009u:
        case 0x202Fu:
        case 0x205Fu: return 0.20f;   // PUNCT / THIN / NARROW NBSP / MMSP
        case 0x200Au: return 0.10f;   // HAIR SPACE
        default: return 0.f;
    }
}

bool isBreakableSpaceCodepoint(uint32_t cp) {
    if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r') {
        return true;
    }
    return (cp >= 0x2000u && cp <= 0x200Au) || cp == 0x205Fu || cp == 0x3000u;
}

// ---------------------------------------------------------------------------
// Font metrics and glyph measurement
// ---------------------------------------------------------------------------

struct Metrics {
    float ascent;   // pixels above the baseline
    float descent;  // pixels below the baseline
    float leading;  // extra leading the face asks for
};

// FreeType's FT_Size_Metrics already carries the signs the layout wants:
// sm.ascender is POSITIVE (it points UP from the baseline) and sm.descender is
// NEGATIVE.  The port used to negate the ascender, so the ascent came out
// negative, the line height (ascent + descent) came out negative, and the
// `lineHeight <= 0` fallback below quietly replaced it with the font size.
// That is the "silent fallback is worse than a wrong number" case: the
// published boundsH was the font size instead of the real line box, and the
// two sign errors cancelled inside the rasteriser, so nothing looked broken.
Metrics metricsOf(FT_Face face) {
    Metrics m{0.f, 0.f, 0.f};
    if (face == nullptr || face->size == nullptr) {
        return m;
    }
    const FT_Size_Metrics& sm = face->size->metrics;
    const float ascent = static_cast<float>(sm.ascender) / 64.0f;
    const float descent = static_cast<float>(-sm.descender) / 64.0f;
    const float height = static_cast<float>(sm.height) / 64.0f;
    m.ascent = ceilf(ascent);
    m.descent = ceilf(descent);
    m.leading = height - (ascent + descent);
    if (m.leading < 0.f) {
        m.leading = 0.f;
    }
    return m;
}

// The face that actually carries a codepoint, plus its glyph index.
// Fallback order:
//   1. primary face (the game's own requested face)
//   2. bundled CJK bootstrap face (NotoSansCJKsc-RR3Bootstrap.otf)
//   3. r3_symbols.ttf for PUA icon codepoints U+F000..U+F0FF
//   4. Horizon OS shared fonts (SC, ExtSC, Standard/JP/EU, TC, KO, NintendoExt)
FT_UInt glyphIndex(FT_Face face, FT_Face fallback, uint32_t codepoint,
                   FT_Face* used) {
    FT_UInt index = face != nullptr ? FT_Get_Char_Index(face, codepoint) : 0;
    *used = face;
    if (index != 0) {
        return index;
    }
    // Art/icon/decal fonts (r3_symbols.ttf, r3_decals.ttf) must NEVER fall back
    // to CJK or Horizon OS text faces for unmapped slots, or missing art glyphs
    // turn into mojibake Latin/Kanji letters.
    if (isArtFace(face)) {
        return 0;
    }
    if (codepoint >= 0xF000u && codepoint <= 0xF0FFu && rr3::gfxIconFontEnabled()) {
        FT_Face sym = openFace("romfs:/ui/r3_symbols.ttf");
        if (sym != nullptr && sym != face) {
            const FT_UInt alt = FT_Get_Char_Index(sym, codepoint);
            if (alt != 0) {
                *used = sym;
                return alt;
            }
        }
    }
    // Prefer verified in-RAM Switch OS shared TrueType fonts BEFORE hitting
    // file-backed 16.4 MB CFF NotoSansCJKsc-RR3Bootstrap.otf (~15x faster cold
    // CJK menu text rasterization on real Switch; emulator stub fonts fail
    // verifySharedRamFace() and fall through cleanly to Noto OTF below!).
    const rr3::platform::OverlayLanguage lang =
        rr3::platform::effectiveOverlayLanguage(rr3::switchPlatformSettings());
    auto orderedSlot = [&](size_t i) -> size_t {
        if (lang == rr3::platform::OverlayLanguage::ZhHant) {
            static constexpr size_t kTwOrder[kSharedFontCount] = {3, 2, 0, 1, 4, 5};
            return kTwOrder[i];
        }
        if (lang == rr3::platform::OverlayLanguage::Ja) {
            static constexpr size_t kJaOrder[kSharedFontCount] = {2, 3, 0, 1, 4, 5};
            return kJaOrder[i];
        }
        return i;
    };
    if (!(codepoint >= 0xF000u && codepoint <= 0xF0FFu)) {
        for (size_t i = 0; i < kSharedFontCount; ++i) {
            FT_Face shared = verifiedSharedFontFace(orderedSlot(i));
            if (shared == nullptr || shared == face) {
                continue;
            }
            const FT_UInt alt = FT_Get_Char_Index(shared, codepoint);
            if (alt != 0) {
                *used = shared;
                return alt;
            }
        }
    }
    if (fallback != nullptr && fallback != face) {
        const FT_UInt alt = FT_Get_Char_Index(fallback, codepoint);
        if (alt != 0) {
            *used = fallback;
            return alt;
        }
    }
    for (size_t i = 0; i < kSharedFontCount; ++i) {
        FT_Face shared = sharedFontFace(orderedSlot(i));
        if (shared == nullptr || shared == face) {
            continue;
        }
        const FT_UInt alt = FT_Get_Char_Index(shared, codepoint);
        if (alt != 0) {
            *used = shared;
            return alt;
        }
    }
    return 0;
}

// Direct-mapped per-(primaryFace, fallbackFace, pixels, codepoint) metric
// cache. The guest re-measures the same UI strings thousands of times per
// menu transition (e.g. 13,750 init/initWithParagraph calls in one frame for
// 173 unique strings). Caching advance + rendered bitmap box eliminates both
// Pass 1 FT_Load_Glyph(DEFAULT) and Pass 3 FT_Load_Glyph(RENDER) on every hit.
struct GlyphMetricEntry {
    uintptr_t primaryFace;
    uintptr_t fallbackFace;
    uint32_t pixels;
    uint32_t codepoint;
    FT_Face resolvedFace;
    FT_UInt glyphIndex;
    float advance;
    int16_t bitmapLeft;
    int16_t bitmapTop;
    uint16_t bitmapWidth;
    uint16_t bitmapRows;
    uint8_t valid;
    uint8_t hasBitmap;
    uint8_t pad[2];
};

constexpr size_t kGlyphMetricCacheSlots = 8192;  // power of two
GlyphMetricEntry g_glyphMetricCache[kGlyphMetricCacheSlots]{};

inline size_t glyphMetricHash(uintptr_t primaryFace, uintptr_t fallbackFace,
                              uint32_t pixels, uint32_t codepoint) {
    uint64_t h = static_cast<uint64_t>(codepoint) * 2654435761ULL;
    h ^= static_cast<uint64_t>(pixels) * 2246822519ULL;
    h ^= (static_cast<uint64_t>(primaryFace) >> 4) * 3266489917ULL;
    h ^= (static_cast<uint64_t>(fallbackFace) >> 4) * 668265263ULL;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return static_cast<size_t>(h & (kGlyphMetricCacheSlots - 1));
}

const GlyphMetricEntry& resolveGlyphMetrics(FT_Face face, FT_Face fallback,
                                            float sizePx, uint32_t codepoint) {
    const uint32_t pixels = static_cast<uint32_t>(sizePx + 0.5f);
    const uintptr_t pKey = reinterpret_cast<uintptr_t>(face);
    const uintptr_t fKey = reinterpret_cast<uintptr_t>(fallback);
    const size_t slot = glyphMetricHash(pKey, fKey, pixels, codepoint);
    GlyphMetricEntry& entry = g_glyphMetricCache[slot];
    if (entry.valid && entry.primaryFace == pKey &&
        entry.fallbackFace == fKey && entry.pixels == pixels &&
        entry.codepoint == codepoint) {
        return entry;
    }

    entry.primaryFace = pKey;
    entry.fallbackFace = fKey;
    entry.pixels = pixels;
    entry.codepoint = codepoint;
    entry.resolvedFace = nullptr;
    entry.glyphIndex = 0;
    entry.advance = 0.f;
    entry.bitmapLeft = 0;
    entry.bitmapTop = 0;
    entry.bitmapWidth = 0;
    entry.bitmapRows = 0;
    entry.hasBitmap = 0;
    entry.valid = 1;

    if (isZeroWidthCodepoint(codepoint)) {
        return entry;
    }

    // Check primary + CJK first; if an exotic Unicode space is absent from
    // both, synthesize a clean space advance instead of drawing .notdef.
    const float exoticFactor = exoticSpaceEmFactor(codepoint);
    if (exoticFactor > 0.f) {
        FT_UInt idx = face != nullptr ? FT_Get_Char_Index(face, codepoint) : 0;
        if (idx == 0) {
            entry.advance = (sizePx > 0.f ? sizePx : 16.f) * exoticFactor;
            return entry;
        }
    }

    if (codepoint == '\t') {
        FT_UInt spIdx = face != nullptr ? FT_Get_Char_Index(face, ' ') : 0;
        if (face != nullptr && spIdx != 0) {
            sizeFace(face, sizePx);
            if (FT_Load_Glyph(face, spIdx, FT_LOAD_DEFAULT) == 0) {
                entry.advance =
                    static_cast<float>(face->glyph->advance.x) / 64.0f * 4.0f;
                return entry;
            }
        }
        entry.advance = (sizePx > 0.f ? sizePx : 16.f) * 1.0f;
        return entry;
    }

    FT_Face glyphFace = face;
    const FT_UInt index = glyphIndex(face, fallback, codepoint, &glyphFace);
    entry.resolvedFace = glyphFace;
    entry.glyphIndex = index;

    if (glyphFace != nullptr) {
        sizeFace(glyphFace, sizePx);
        if (FT_Load_Glyph(glyphFace, index,
                          FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) == 0) {
            const FT_GlyphSlot gslot = glyphFace->glyph;
            entry.advance = static_cast<float>(gslot->advance.x) / 64.0f;
            if (gslot->format == FT_GLYPH_FORMAT_BITMAP &&
                gslot->bitmap.width > 0 && gslot->bitmap.rows > 0) {
                entry.hasBitmap = 1;
                entry.bitmapLeft = static_cast<int16_t>(gslot->bitmap_left);
                entry.bitmapTop = static_cast<int16_t>(gslot->bitmap_top);
                entry.bitmapWidth = static_cast<uint16_t>(gslot->bitmap.width);
                entry.bitmapRows = static_cast<uint16_t>(gslot->bitmap.rows);
            }
        }
    }
    return entry;
}

// ---------------------------------------------------------------------------
// UTF-8
// ---------------------------------------------------------------------------

// Decodes one codepoint. Returns the number of bytes consumed, or 0 when the
// input is not valid UTF-8 (in which case the byte is consumed as U+FFFD).
size_t decodeUtf8(const char* text, size_t len, size_t at, uint32_t* out) {
    const unsigned char c = static_cast<unsigned char>(text[at]);
    size_t extra = 0;
    uint32_t value = 0;
    if (c < 0x80) {
        value = c;
    } else if ((c & 0xE0) == 0xC0) {
        extra = 1;
        value = c & 0x1Fu;
    } else if ((c & 0xF0) == 0xE0) {
        extra = 2;
        value = c & 0x0Fu;
    } else if ((c & 0xF8) == 0xF0) {
        extra = 3;
        value = c & 0x07u;
    } else {
        *out = 0xFFFD;
        return 1;
    }
    if (at + extra >= len) {
        *out = 0xFFFD;
        return 1;
    }
    for (size_t i = 1; i <= extra; ++i) {
        const unsigned char cc = static_cast<unsigned char>(text[at + i]);
        if ((cc & 0xC0) != 0x80) {
            *out = 0xFFFD;
            return 1;
        }
        value = (value << 6) | (cc & 0x3Fu);
    }
    *out = value;
    return extra + 1;
}

// ---------------------------------------------------------------------------
// The layout
// ---------------------------------------------------------------------------

struct Item {
    uint32_t codepoint;
    size_t byteOffset;
    size_t byteLength;
    float advance;
    FT_Face resolvedFace;
    FT_UInt glyphIndex;
    int16_t bitmapLeft;
    int16_t bitmapTop;
    uint16_t bitmapWidth;
    uint16_t bitmapRows;
    bool isSpace;
    bool hasBitmap;
};

constexpr size_t kMaxItems = 4096;
constexpr size_t kMaxLines = 64;

struct Line {
    size_t start;   // byte offset of the first byte on the line
    size_t end;     // byte offset just past the last byte on the line
    float width;    // advance width, trailing spaces excluded
    float left;     // x of the line inside the paragraph
    float inkLeft, inkTop, inkRight, inkBottom;  // union of the line's ink,
                                                  // relative to the baseline
    bool hasInk;
};

struct Layout {
    Line lines[kMaxLines];
    size_t lineCount;
    Metrics metrics;
};

// Defined further down, next to the rest of the instrument.
void noteFace(const char* romfsPath, FT_Face face, FT_Error error, float sizePx,
              FT_Error sizeError);
void noteGlyph(uint32_t codepoint, FT_Face face, FT_UInt index, int left, int top,
               int width, int rows, float advance);

void layoutParagraph(const char* text, size_t len, FT_Face face,
                     FT_Face fallback, float sizePx, float widthScale,
                     float wrapWidth, bool wrap, int alignment, Layout* out) {
    memset(out, 0, sizeof(*out));
    out->metrics = metricsOf(face);

    // Pass 1: measure every codepoint once via the per-glyph metric cache.
    static Item items[kMaxItems];
    // The same measurement, in the shape the shared breaker wants. It is a
    // separate array so the breaker stays free of the port's byte offsets.
    static rr3::glyphwrap::Item wrapItems[kMaxItems];
    size_t itemCount = 0;

    size_t at = 0;
    while (at < len && itemCount < kMaxItems) {
        uint32_t codepoint = 0;
        const size_t used = decodeUtf8(text, len, at, &codepoint);
        const GlyphMetricEntry& gm =
            resolveGlyphMetrics(face, fallback, sizePx, codepoint);
        Item& item = items[itemCount];
        item.codepoint = codepoint;
        item.byteOffset = at;
        item.byteLength = used;
        item.advance = gm.advance * widthScale;
        item.resolvedFace = gm.resolvedFace;
        item.glyphIndex = gm.glyphIndex;
        item.bitmapLeft = gm.bitmapLeft;
        item.bitmapTop = gm.bitmapTop;
        item.bitmapWidth = gm.bitmapWidth;
        item.bitmapRows = gm.bitmapRows;
        item.isSpace = isBreakableSpaceCodepoint(codepoint);
        item.hasBitmap = gm.hasBitmap != 0;
        rr3::glyphwrap::Item& wrapItem = wrapItems[itemCount];
        wrapItem.codepoint = codepoint;
        wrapItem.advance = item.advance;
        wrapItem.isSpace = item.isSpace;
        ++itemCount;
        at += used;
    }

    // Pass 2: break the items into lines.
    //
    // THE BREAKER IS rr3::glyphwrap::breakLines, the same code the host
    // self-test runs against the game's own font. It breaks where Android's
    // StaticLayout breaks: between the characters of a CJK run, at the
    // spaces of a Latin text, and never before a closing punctuation mark.
    rr3::glyphwrap::Line segments[kMaxLines];
    const size_t segmentCount = rr3::glyphwrap::breakLines(
        wrapItems, itemCount, wrapWidth, wrap, segments, kMaxLines);
    for (size_t s = 0; s < segmentCount; ++s) {
        Line& line = out->lines[s];
        const size_t first = segments[s].first;
        const size_t end = segments[s].end;
        line.start = first < itemCount ? items[first].byteOffset : len;
        line.end = end > first
                       ? items[end - 1].byteOffset + items[end - 1].byteLength
                       : line.start;
        line.width = segments[s].width;
        line.left = 0.f;
        line.hasInk = false;
    }
    out->lineCount = segmentCount;

    // Pass 3: the ink box of every line, relative to that line's baseline.
    // Uses the cached bitmap boxes captured during Pass 1 (zero FreeType calls).
    for (size_t l = 0; l < out->lineCount; ++l) {
        Line& line = out->lines[l];
        float pen = 0.f;
        const size_t first = segments[l].first;
        const size_t end = segments[l].end;
        for (size_t k = first; k < end && k < itemCount; ++k) {
            const Item& item = items[k];
            if (!item.isSpace && item.hasBitmap) {
                noteGlyph(item.codepoint, item.resolvedFace, item.glyphIndex,
                          item.bitmapLeft, item.bitmapTop, item.bitmapWidth,
                          item.bitmapRows,
                          widthScale != 0.f ? item.advance / widthScale : 0.f);
                const float left =
                    pen + static_cast<float>(item.bitmapLeft) * widthScale;
                const float right =
                    left + static_cast<float>(item.bitmapWidth) * widthScale;
                const float top = -static_cast<float>(item.bitmapTop);
                const float bottom =
                    top + static_cast<float>(item.bitmapRows);
                if (!line.hasInk) {
                    line.inkLeft = left;
                    line.inkRight = right;
                    line.inkTop = top;
                    line.inkBottom = bottom;
                    line.hasInk = true;
                } else {
                    if (left < line.inkLeft) line.inkLeft = left;
                    if (right > line.inkRight) line.inkRight = right;
                    if (top < line.inkTop) line.inkTop = top;
                    if (bottom > line.inkBottom) line.inkBottom = bottom;
                }
            }
            pen += item.advance;
        }
    }

    // Pass 4: the horizontal alignment of every line, and the paragraph box.
    float minLeft = 0.f;
    float maxRight = 0.f;
    for (size_t l = 0; l < out->lineCount; ++l) {
        Line& line = out->lines[l];
        const float reference = wrap || wrapWidth > 0.f ? wrapWidth : line.width;
        float left = 0.f;
        if (alignment == 1) {  // ALIGN_OPPOSITE
            left = reference - line.width;
        } else if (alignment == 2) {  // ALIGN_CENTER
            left = (reference - line.width) * 0.5f;
        }
        line.left = left;
        const float right = left + line.width;
        if (l == 0) {
            minLeft = left;
            maxRight = right;
        } else {
            if (left < minLeft) minLeft = left;
            if (right > maxRight) maxRight = right;
        }
    }
    (void)minLeft;
    (void)maxRight;
}

// ---------------------------------------------------------------------------
// The render state
// ---------------------------------------------------------------------------
//
// The guest keeps one GlyphVector per text element and asks it to re-render
// later (renderToTexture), so the TEXT has to outlive the call that carried
// it. The port's fake-object pool recycles a slot every 512 objects, so the
// text cannot live in the facade; it lives here, keyed by the object's
// handle.

// What the raster needs to know about the layout.
struct RenderPlan {
    bool paragraph;
    float lineHeight;
    float ascent;
    float boundsLeft;
    float pixelTopOffset;
    float singleOriginX;  // the single-line (init) path
    float singleOriginY;
    int32_t textureWidth;
    int32_t textureHeight;
    size_t usedLines;
};

// The six float metrics and the line count the guest reads back after
// init()/createTexture(). They describe ONE measurement, so they travel with
// the raster that measurement produced.
struct PublishedMetrics {
    float offsetX;
    float offsetY;
    float boundsW;
    float boundsH;
    float pixelBoundsW;
    float pixelBoundsH;
    int32_t numLines;
};

struct RenderState {
    bool inUse;
    uintptr_t object;
    char* text;
    size_t textLen;
    size_t textCap;
    float sizePx;
    float widthScale;
    bool bold;
    char fontPath[96];
    // The layout the measurement produced, kept so createTexture() can
    // rasterise exactly what was measured. The Java's createTexture() reads
    // m_layout, m_bounds and m_text, so the port has to keep the same three
    // things alive between the init call and the createTexture call.
    Layout layout;
    RenderPlan plan;
    // The metrics as they were MEASURED for this text. The guest reads them
    // back when it draws the texture, so they have to be published with the
    // raster, not with whatever measurement happened to be last on the
    // handle.
    PublishedMetrics published;
    bool hasLayout;
};

// THE TABLE HAS TO COVER EVERY LIVE GlyphVector.
//
// The port's fake-object pool (jni_bridge.cpp, kFakeObjectSlots = 1024) hands
// out one handle per live Java object. The size is twice the pool on purpose
// so a recycled handle can never evict another live GlyphVector's layout.
constexpr size_t kStateCount = 16384;
constexpr size_t kStateHashSize = 32768;  // power of two, 2x kStateCount
RenderState g_states[kStateCount];
size_t g_stateUsedCount = 0;
size_t g_stateEvictCursor = 0;
size_t g_stateFreeStack[kStateCount]{};
size_t g_stateFreeTop = 0;
size_t g_stateTombstones = 0;
int16_t g_stateHash[kStateHashSize];  // 0 = empty, -1 = tombstone, slotIndex + 1 = occupied

inline size_t stateHashSlot(uintptr_t object) {
    uint64_t h = static_cast<uint64_t>(object) * 11400714819323198485ULL;
    return static_cast<size_t>((h >> 49) & (kStateHashSize - 1));
}

void stateHashInsert(uintptr_t object, size_t slotIndex) {
    size_t bucket = stateHashSlot(object);
    size_t firstTombstone = kStateHashSize;
    for (size_t probe = 0; probe < kStateHashSize; ++probe) {
        const int16_t entry = g_stateHash[bucket];
        if (entry == 0) {
            const size_t dest =
                firstTombstone < kStateHashSize ? firstTombstone : bucket;
            if (firstTombstone < kStateHashSize && g_stateTombstones > 0) {
                --g_stateTombstones;
            }
            g_stateHash[dest] = static_cast<int16_t>(slotIndex + 1);
            return;
        }
        if (entry < 0) {
            if (firstTombstone >= kStateHashSize) {
                firstTombstone = bucket;
            }
        } else if (g_states[static_cast<size_t>(entry - 1)].object == object) {
            g_stateHash[bucket] = static_cast<int16_t>(slotIndex + 1);
            return;
        }
        bucket = (bucket + 1) & (kStateHashSize - 1);
    }
    if (firstTombstone < kStateHashSize) {
        if (g_stateTombstones > 0) {
            --g_stateTombstones;
        }
        g_stateHash[firstTombstone] = static_cast<int16_t>(slotIndex + 1);
    }
}

void stateHashRebuild() {
    memset(g_stateHash, 0, sizeof(g_stateHash));
    g_stateTombstones = 0;
    for (size_t i = 0; i < g_stateUsedCount; ++i) {
        if (g_states[i].inUse) {
            stateHashInsert(g_states[i].object, i);
        }
    }
}

RenderState* stateFor(uintptr_t object) {
    if (object == 0) {
        return nullptr;
    }
    size_t bucket = stateHashSlot(object);
    for (size_t probe = 0; probe < kStateHashSize; ++probe) {
        const int16_t entry = g_stateHash[bucket];
        if (entry == 0) {
            return nullptr;
        }
        if (entry > 0) {
            RenderState& candidate = g_states[static_cast<size_t>(entry - 1)];
            if (candidate.inUse && candidate.object == object) {
                return &candidate;
            }
        }
        bucket = (bucket + 1) & (kStateHashSize - 1);
    }
    return nullptr;
}

void releaseState(uintptr_t object) {
    if (object == 0) {
        return;
    }
    size_t bucket = stateHashSlot(object);
    for (size_t probe = 0; probe < kStateHashSize; ++probe) {
        const int16_t entry = g_stateHash[bucket];
        if (entry == 0) {
            return;
        }
        if (entry > 0) {
            const size_t slotIndex = static_cast<size_t>(entry - 1);
            RenderState& candidate = g_states[slotIndex];
            if (candidate.inUse && candidate.object == object) {
                free(candidate.text);
                candidate.text = nullptr;
                candidate.textLen = 0;
                candidate.textCap = 0;
                candidate.inUse = false;
                candidate.object = 0;
                candidate.hasLayout = false;
                g_stateHash[bucket] = -1;
                ++g_stateTombstones;
                if (g_stateFreeTop < kStateCount) {
                    g_stateFreeStack[g_stateFreeTop++] = slotIndex;
                }
                if (g_stateTombstones >= kStateCount / 4) {
                    stateHashRebuild();
                }
                return;
            }
        }
        bucket = (bucket + 1) & (kStateHashSize - 1);
    }
}

RenderState* acquireState(uintptr_t object) {
    RenderState* existing = stateFor(object);
    if (existing != nullptr) {
        return existing;
    }
    size_t slotIndex = kStateCount;
    if (g_stateFreeTop > 0) {
        slotIndex = g_stateFreeStack[--g_stateFreeTop];
    } else if (g_stateUsedCount < kStateCount) {
        slotIndex = g_stateUsedCount++;
    } else {
        // Every slot is busy. Release and reuse in ring order, rebuilding the
        // hash table so stale entries cannot linger.
        slotIndex = g_stateEvictCursor;
        g_stateEvictCursor = (g_stateEvictCursor + 1) % kStateCount;
        free(g_states[slotIndex].text);
        g_states[slotIndex].text = nullptr;
        g_states[slotIndex].textCap = 0;
        g_states[slotIndex].inUse = false;
        g_states[slotIndex].object = 0;
        stateHashRebuild();
    }
    RenderState* slot = &g_states[slotIndex];
    slot->inUse = true;
    slot->object = object;
    slot->text = nullptr;
    slot->textLen = 0;
    slot->textCap = 0;
    // The layout belongs to the text that was just measured. Clearing it
    // here means a slot that is handed out again can never carry the
    // previous object's layout into a new raster.
    slot->hasLayout = false;
    slot->sizePx = 48.f;
    slot->widthScale = 1.f;
    slot->bold = false;
    slot->fontPath[0] = '\0';
    stateHashInsert(object, slotIndex);
    return slot;
}

// Drops the render state of one object handle, if it has one. The render
// state is keyed by the same address as the facade, and the fake-object pool
// hands a recycled address to a different GlyphVector, so the previous
// occupant's text and layout must not survive the new one: a createTexture()
// that arrives before the new object's own init() would otherwise upload the
// previous occupant's raster under this object's metrics.
void discardState(uintptr_t object) {
    RenderState* state = stateFor(object);
    if (state == nullptr) {
        return;
    }
    free(state->text);
    state->text = nullptr;
    state->textLen = 0;
    state->textCap = 0;
    state->hasLayout = false;
}

// The instrument.
//
// The face and the glyph are the two places a wrong number can hide, so both
// are reported once: which file was opened, whether the pixel size took, and
// what the first glyph actually looked like. A run that shows a sane em and a
// sane glyph box has a real raster; one that does not has a font problem, and
// the difference is not visible in a screenshot.
void noteFace(const char* romfsPath, FT_Face face, FT_Error error, float sizePx,
              FT_Error sizeError) {
    // Open-addressing hash set (O(1) lookup) replacing the previous O(N)
    // scan over up to 4096 entries on every init/initWithParagraph call.
    constexpr size_t kGlyphFaceSlots = 4096;  // power of two
    static uint64_t seenHashes[kGlyphFaceSlots] = {0};
    static size_t seenCount = 0;
    uint64_t hash = 1469598103934665603ULL;
    for (const char* p = romfsPath; p != nullptr && *p != '\0'; ++p) {
        hash ^= static_cast<uint8_t>(*p);
        hash *= 1099511628211ULL;
    }
    hash ^= static_cast<uint64_t>(static_cast<int64_t>(sizePx * 16.0));
    hash *= 1099511628211ULL;
    if (hash == 0) {
        hash = 1;
    }
    size_t bucket = static_cast<size_t>(hash & (kGlyphFaceSlots - 1));
    for (size_t probe = 0; probe < kGlyphFaceSlots; ++probe) {
        const uint64_t existing = seenHashes[bucket];
        if (existing == hash) {
            return;
        }
        if (existing == 0) {
            if (seenCount < kGlyphFaceSlots - 64) {
                seenHashes[bucket] = hash;
                ++seenCount;
            }
            break;
        }
        bucket = (bucket + 1) & (kGlyphFaceSlots - 1);
    }
    const float em = face != nullptr && face->size != nullptr
                         ? static_cast<float>(face->units_per_EM)
                         : 0.f;
    // The ascent is POSITIVE here, like every other place in the port: the
    // face's ascender points up from the baseline and FreeType already stores
    // it that way.  The log used to print it negated, which hid the sign error
    // in metricsOf() behind a plausible-looking negative number.
    const float ascent = face != nullptr && face->size != nullptr
                             ? static_cast<float>(face->size->metrics.ascender) / 64.f
                             : 0.f;
    const float descent = face != nullptr && face->size != nullptr
                              ? static_cast<float>(-face->size->metrics.descender) / 64.f
                              : 0.f;
    const float lineHeight = ascent + descent;
    // THE FACE THAT WAS REALLY OPENED. `romfsPath` is what the guest asked
    // for; the face may be a different file entirely, and the difference
    // has to be visible in the log.
    const char* actual = facePath(face);
    // "substituted" HAS TO MEAN "THE PORT DID NOT USE THE FACE THE GUEST
    // NAMED".  It used to compare the guest's path against the romfs path,
    // and the guest's path is always a card path (sdmc:/...), so the
    // comparison was ALWAYS true: every line said substituted=1, including
    // the ones where the guest's own face was opened.  A field that is
    // always 1 measures nothing.  The names are what have to be compared:
    // the guest names "ConduitITCPro-Medium.otf" and the port opens
    // "romfs:/ui/ConduitITCPro-Medium.otf" -- the same face.
    const char* actualBase = basenameOf(actual);
    const char* requestedBase = basenameOf(romfsPath);
    const int substituted =
        (actualBase == nullptr || requestedBase == nullptr ||
         strcmp(actualBase, requestedBase) != 0) ? 1 : 0;
    char details[384];
    snprintf(details, sizeof(details),
             "req=%s face=%s substituted=%d symbol=%d openErr=%d sizeErr=%d "
             "size=%.1f upem=%.0f ascentPx=%.1f descentPx=%.1f lineH=%.1f "
             "scalable=%d glyphs=%ld",
             romfsPath, actual,
             substituted,
             isNonTextFace(basenameOf(romfsPath)) ? 1 : 0,
             (int)error, (int)sizeError, sizePx, em, ascent, descent, lineHeight,
             face != nullptr ? (face->face_flags & FT_FACE_FLAG_SCALABLE) ? 1 : 0 : 0,
             face != nullptr ? static_cast<long>(face->num_glyphs) : 0L);
    rr3::guestViewWideLog("glyph-face", 0, 0, details);
}

void noteGlyph(uint32_t codepoint, FT_Face face, FT_UInt index, int left, int top,
               int width, int rows, float advance) {
    static unsigned s_glyphLines = 0;
    if (s_glyphLines >= 16) {
        return;
    }
    ++s_glyphLines;
    char details[224];
    snprintf(details, sizeof(details),
             "cp=U+%04X idx=%u face=%s left=%d top=%d w=%d h=%d advance=%.1f",
             codepoint, index, face != nullptr ? "primary" : "none", left, top, width,
             rows, advance);
    rr3::guestViewWideLog("glyph-glyph", 0, 0, details);
}

// ---------------------------------------------------------------------------
// The raster
// ---------------------------------------------------------------------------

// Two buffers: the 8-bit coverage the glyphs are drawn into, and the RGBA
// texels that go to the GPU. One buffer cannot be both.
uint8_t* g_coverage = nullptr;
size_t g_coverageCapacity = 0;
uint8_t* g_texels = nullptr;
size_t g_texelCapacity = 0;

uint8_t* growBuffer(uint8_t*& buffer, size_t& capacity, size_t bytes) {
    if (bytes > capacity) {
        uint8_t* grown = static_cast<uint8_t*>(realloc(buffer, bytes));
        if (grown == nullptr) {
            return nullptr;
        }
        buffer = grown;
        capacity = bytes;
    }
    return buffer;
}

// Average the source coverage over the destination pixel, including any
// fractional glyph edge. Condensing a stroke should reduce its coverage,
// even when no destination pixel centre lands inside it.
void blitScaledGlyphRow(const uint8_t* src, int cols, uint8_t* dst, int width,
                        double left, double widthScale) {
    const double right = left + cols * widthScale;
    const int begin = static_cast<int>(fmax(0.0, fmin(width, floor(left))));
    const int end = static_cast<int>(fmax(0.0, fmin(width, ceil(right))));
    for (int x = begin; x < end; ++x) {
        const double first = fmax(0.0, (x - left) / widthScale);
        const double last = fmin(cols, (x + 1.0 - left) / widthScale);
        double coverage = 0.0;
        for (int col = static_cast<int>(first); col < last; ++col) {
            const double span = fmin(last, col + 1.0) - fmax(first, col);
            coverage += src[col] * span;
        }
        const uint8_t value = static_cast<uint8_t>(coverage * widthScale + 0.5);
        if (value > dst[x]) {
            dst[x] = value;
        }
    }
}

// Draws `text` as one line into an 8-bit coverage buffer.
//
// `originX`/`originY` place the baseline. The buffer is `width` x `height`.
void rasterizeLine(FT_Face face, FT_Face fallback, float sizePx,
                   const char* text, size_t len, float widthScale,
                   float originX, float originY, int width, int height,
                   uint8_t* buffer, bool clear) {
    // The buffer is cleared ONCE per texture, not once per line: a paragraph
    // draws every line into the same bitmap, and clearing per line erased the
    // lines already drawn.
    if (clear) {
        memset(buffer, 0, static_cast<size_t>(width) * static_cast<size_t>(height));
    }
    if (face == nullptr || text == nullptr) {
        return;
    }
    const int baselineY = static_cast<int>(originY + 0.5f);
    float pen = originX;
    size_t at = 0;
    while (at < len) {
        uint32_t codepoint = 0;
        const size_t used = decodeUtf8(text, len, at, &codepoint);
        const GlyphMetricEntry& gm =
            resolveGlyphMetrics(face, fallback, sizePx, codepoint);
        if (gm.hasBitmap && gm.resolvedFace != nullptr) {
            sizeFace(gm.resolvedFace, sizePx);
            if (FT_Load_Glyph(gm.resolvedFace, gm.glyphIndex,
                              FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) == 0) {
                const FT_GlyphSlot slot = gm.resolvedFace->glyph;
                if (slot->format == FT_GLYPH_FORMAT_BITMAP &&
                    slot->bitmap.width > 0 && slot->bitmap.rows > 0) {
                    const float left = pen + slot->bitmap_left * widthScale;
                    const int top = baselineY - slot->bitmap_top;
                    const int rows = static_cast<int>(slot->bitmap.rows);
                    const int cols = static_cast<int>(slot->bitmap.width);
                    const int pitch = slot->bitmap.pitch;
                    for (int row = 0; row < rows; ++row) {
                        const int y = top + row;
                        if (y < 0 || y >= height) {
                            continue;
                        }
                        // FreeType's pitch is positive for a normal render, but a
                        // negative pitch means the rows run backwards.
                        const unsigned char* src =
                            pitch >= 0
                                ? slot->bitmap.buffer + static_cast<size_t>(row) * pitch
                                : slot->bitmap.buffer +
                                      static_cast<size_t>(rows - 1 - row) *
                                          static_cast<size_t>(-pitch);
                        uint8_t* dst = buffer + static_cast<size_t>(y) * width;
                        if (widthScale != 1.f) {
                            blitScaledGlyphRow(src, cols, dst, width, left, widthScale);
                            continue;
                        }
                        const int firstX = static_cast<int>(left + 0.5f);
                        for (int col = 0; col < cols; ++col) {
                            const int x = firstX + col;
                            if (x < 0 || x >= width) {
                                continue;
                            }
                            if (src[col] > dst[x]) {
                                dst[x] = src[col];
                            }
                        }
                    }
                }
            }
        }
        pen += gm.advance * widthScale;
        at += used;
    }
}

// ---------------------------------------------------------------------------
// The facade helpers
// ---------------------------------------------------------------------------

GlyphVectorFacade* facadeFor(uintptr_t object) {
    if (object == 0) {
        return nullptr;
    }
    GlyphVectorFacade* facade = reinterpret_cast<GlyphVectorFacade*>(object);
    if (facade->magic != kGlyphVectorMagic) {
        return nullptr;
    }
    return facade;
}

int nextPowerOfTwo(int value) {
    int result = 1;
    while (result < value) {
        result <<= 1;
    }
    return result;
}

// ---------------------------------------------------------------------------
// The instrument
// ---------------------------------------------------------------------------
//
// One line per distinct (method, size) so a run can say what the port did,
// not only that the class resolved. The positive control is the Font line
// the same run prints, so a run with no GlyphVector line is a real absence
// and not a broken logger.

void noteGlyphVector(const char* what, const GlyphVectorFacade* facade,
                     size_t textLen, float sizePx, const char* text) {
    if (!rr3::gfxPerCallLog()) {
        return;
    }
    // The first few calls of each kind, NOT one line per distinct key: the
    // key-only version logged the first occurrence of each size and so
    // reported "textLen=0" for every one of them, which reads like "the text
    // never arrives" and cannot tell "never arrived" from "arrived after the
    // first sample".
    static char lastKey[64] = {0};
    char key[64];
    snprintf(key, sizeof(key), "%s|%.1f", what, sizePx);
    const bool sameKey = strcmp(lastKey, key) == 0;
    snprintf(lastKey, sizeof(lastKey), "%s", key);
    static unsigned s_lines = 0;
    if (sameKey && s_lines >= 24) {
        return;
    }
    ++s_lines;
    char preview[96];
    preview[0] = '\0';
    if (text != nullptr) {
        size_t n = 0;
        while (n < 60 && text[n] != '\0' && text[n] != '\n') {
            preview[n] = text[n];
            ++n;
        }
        preview[n] = '\0';
    }
    char details[384];
    snprintf(details, sizeof(details),
             "method=%s textLen=%u size=%.1f lines=%d offsetX=%.1f offsetY=%.1f "
             "boundsW=%.1f boundsH=%.1f pixelW=%.1f pixelH=%.1f texId=%d "
             "texW=%d texH=%d text=\"%s\"",
             what, static_cast<unsigned>(textLen), sizePx,
             facade != nullptr ? facade->numLines : 0,
             facade != nullptr ? facade->offsetX : 0.f,
             facade != nullptr ? facade->offsetY : 0.f,
             facade != nullptr ? facade->boundsW : 0.f,
             facade != nullptr ? facade->boundsH : 0.f,
             facade != nullptr ? facade->pixelBoundsW : 0.f,
             facade != nullptr ? facade->pixelBoundsH : 0.f,
             facade != nullptr ? facade->texId : -1,
             facade != nullptr ? facade->texWidth : 0,
             facade != nullptr ? facade->texHeight : 0,
             preview);
    rr3::guestViewWideLog("glyph-vector", 0, 0, details);
}

// THE PARAGRAPH'S LAYOUT ARGUMENTS.
//
// WHY THIS LINE EXISTS
// --------------------
// GlyphVector.initWithParagraph(Font, String, float, float, int, int) carries
// four numbers that decide the whole layout: the wrap width, the height
// limit, the break style and the alignment. NONE of them was in the log.
//
// The consequence was concrete. A Chinese paragraph in the career page's
// speech bubble was laid out far wider than the bubble, and the run could
// not say WHY, because the log did not say what wrap width the guest had
// asked for -- the only number that decides the answer. The wrap width
// reaches the port through the JNI variadic block (the guest promotes both
// floats to double itself, at guest 0x12a77dc "fcvt d0, s0" and "fcvt d1,
// s1", and the port narrows them back at jni_bridge.cpp's decodeGuestVarArgs),
// so the number IS available; it simply was never printed.
//
// This line prints it. `wrap` is the guest's wrap width, `maxH` the height
// limit, `break` the break style and `align` the alignment, exactly as the
// guest passed them. `wrapping` says whether the port turned wrapping on at
// all (a width at or above kMaxWrapWidth turns it off), `lines` is the count, and
// `boundsW`/`boundsH` are the box the guest will draw.
//
// WHAT IS LOGGED AND WHAT IS NOT
// ------------------------------
// EVERY initWithParagraph is logged, because this line is the only place the
// guest's wrap width can come from. A run makes about 14,000 of them, so
// there is a cap: past it the line is only written for a paragraph whose
// text is not ASCII, because that is the case under investigation and it is
// rare. The cap is reported when it is reached, so a reader can tell a
// missing line from a logger that stopped.
constexpr size_t kParagraphLogCap = 32768;

void noteParagraph(float wrapWidth, float maxHeight, int breakStyle,
                   int alignment, bool wrapping, size_t layoutLines, size_t usedLines,
                   float boundsW, float boundsH, float sizePx, float widthScale,
                   size_t textLen, const char* text) {
    if (!rr3::gfxPerCallLog()) {
        return;
    }
    bool nonAscii = false;
    if (text != nullptr) {
        for (size_t i = 0; text[i] != '\0' && i < 64; ++i) {
            if (static_cast<unsigned char>(text[i]) >= 0x80) {
                nonAscii = true;
                break;
            }
        }
    }

    static size_t logged = 0;
    if (logged >= kParagraphLogCap) {
        if (!nonAscii) {
            return;
        }
        static bool reported = false;
        if (!reported) {
            reported = true;
            char cap[128];
            snprintf(cap, sizeof(cap),
                     "cap=%u reason=paragraph_log_budget_spent only_non_ascii_is_logged",
                     static_cast<unsigned>(kParagraphLogCap));
            rr3::guestViewWideLog("glyph-para", 0, 0, cap);
        }
    }
    ++logged;

    char preview[96];
    preview[0] = '\0';
    if (text != nullptr) {
        size_t n = 0;
        while (n < 60 && text[n] != '\0' && text[n] != '\n') {
            preview[n] = text[n];
            ++n;
        }
        preview[n] = '\0';
    }
    char details[384];
    snprintf(details, sizeof(details),
             "method=initWithParagraph wrap=%.1f maxH=%.1f break=%d align=%d "
             "wrapping=%d lines=%u layoutLines=%u size=%.1f widthScale=%.1f "
             "textLen=%u boundsW=%.1f boundsH=%.1f text=\"%s\"",
             wrapWidth, maxHeight, breakStyle, alignment, wrapping ? 1 : 0,
             static_cast<unsigned>(usedLines), static_cast<unsigned>(layoutLines),
             sizePx, widthScale, static_cast<unsigned>(textLen), boundsW, boundsH,
             preview);
    rr3::guestViewWideLog("glyph-para", 0, 0, details);
}

// ---------------------------------------------------------------------------
// The four methods
// ---------------------------------------------------------------------------

// Shared body of init() and initWithParagraph().
//
// `paragraph` selects the layout: a single ink box for init(), a word-wrapped
// layout for initWithParagraph().
void renderText(uintptr_t self, uintptr_t fontHandle, const char* text,
                size_t textLen, float wrapWidth, float maxHeight, int breakStyle,
                int alignment, bool paragraph) {
    GlyphVectorFacade* facade = facadeFor(self);
    if (facade == nullptr || text == nullptr) {
        return;
    }

    FontRequest request{};
    fontRequest(fontHandle, &request);

    mutexLock(&g_glyphMutex);
    if (g_library == nullptr && FT_Init_FreeType(&g_library) != 0) {
        g_library = nullptr;
    }
    FT_Face face = nullptr;
    FT_Face fallback = nullptr;
    if (g_library != nullptr) {
        face = openFaceFor(request.path, request.bold);
        if (face != nullptr) {
            const FT_Error sizeError = sizeFace(face, request.sizePx);
            noteFace(request.path, face, 0, request.sizePx, sizeError);
        }
        fallback = isArtFace(face) ? nullptr : cjkFace();
        if (fallback != nullptr) {
            const FT_Error sizeError = sizeFace(fallback, request.sizePx);
            noteFace(kCjkFacePath, fallback, 0, request.sizePx, sizeError);
        }
    }

    const auto spec = rr3::glyphwrap::wrapSpec(paragraph, wrapWidth);
    Layout layout{};
    if (face != nullptr) {
        layoutParagraph(text, textLen, face, fallback, request.sizePx,
                        request.widthScale, spec.width, spec.wrap, alignment,
                        &layout);
    }
    const Metrics metrics = layout.metrics;
    // Android's Layout.getDesiredLineHeight() is the font's ascent + descent +
    // leading, and the game's StaticLayout is built with spacingmult = 1.0 and
    // spacingadd = 0.0 (GlyphVector.java:118), so the line advance IS that
    // height.
    //
    // The metrics come from the PRIMARY typeface -- the one the guest named --
    // exactly as Paint.getFontMetrics() does on Android.  The CJK fallback
    // supplies GLYPHS only; it does not move the line box.  (The CJK ink is
    // 0.94 em and the Latin line box is 1.007 em, or 1.207 em with Conduit's
    // 0.2 em leading, so the ink fits either way.)
    float lineHeight = metrics.ascent + metrics.descent + metrics.leading;
    if (lineHeight <= 0.f) {
        // The face could not be measured.  SAY SO: a silent fallback here is
        // what hid the ascent sign error -- the line height came out negative,
        // the fallback replaced it with the font size, and every published
        // boundsH was the font size instead of the real line box.
        static bool s_loggedNoLineHeight = false;
        if (!s_loggedNoLineHeight) {
            s_loggedNoLineHeight = true;
            rr3::guestViewWideLog("glyph-para", 0, 0,
                                   "NO LINE HEIGHT: the face could not be measured; "
                                   "falling back to the font size");
        }
        lineHeight = request.sizePx > 0.f ? request.sizePx : 1.f;
    }

    // The paragraph box: [minLeft, maxRight] x [0, numLines * lineHeight].
    float boundsLeft = 0.f;
    float boundsRight = 0.f;
    float inkLeft = 0.f;
    float inkTop = 0.f;
    float inkRight = 0.f;
    float inkBottom = 0.f;
    bool hasInk = false;
    float lastLineInkBottom = 0.f;
    size_t usedLines = layout.lineCount;

    // breakStyle 2 (Clip) and 6 (WordWrapTruncate) drop the lines that do
    // not fit the height the guest gave. breakStyle 3/4/5 truncate the text
    // instead, which the port approximates with the same clip. breakStyle 0
    // (WordWrap) and 1 (CharWrap, which the Java falls back to WordWrap for)
    // do not clip at all.
    if (paragraph && maxHeight > 0.f && breakStyle != 0 && breakStyle != 1) {
        const int maxLines = static_cast<int>(maxHeight / lineHeight);
        if (maxLines > 0 && static_cast<size_t>(maxLines) < usedLines) {
            usedLines = static_cast<size_t>(maxLines);
        }
    }

    for (size_t l = 0; l < usedLines; ++l) {
        const Line& line = layout.lines[l];
        const float baseline = static_cast<float>(l) * lineHeight + metrics.ascent;
        const float right = line.left + line.width;
        if (l == 0) {
            boundsLeft = line.left;
            boundsRight = right;
        } else {
            if (line.left < boundsLeft) boundsLeft = line.left;
            if (right > boundsRight) boundsRight = right;
        }
        if (line.hasInk) {
            const float lx = line.inkLeft + line.left;
            const float rx = line.inkRight + line.left;
            const float ty = line.inkTop + baseline;
            const float by = line.inkBottom + baseline;
            if (!hasInk) {
                inkLeft = lx;
                inkRight = rx;
                inkTop = ty;
                inkBottom = by;
                hasInk = true;
            } else {
                if (lx < inkLeft) inkLeft = lx;
                if (rx > inkRight) inkRight = rx;
                if (ty < inkTop) inkTop = ty;
                if (by > inkBottom) inkBottom = by;
            }
            lastLineInkBottom = line.inkBottom;
        }
    }

    if (paragraph) {
        facade->numLines = static_cast<int32_t>(usedLines);
        facade->offsetX = 0.f;
        facade->offsetY = lastLineInkBottom > 0.f ? lastLineInkBottom : 0.f;
        facade->boundsW = boundsRight - boundsLeft;
        facade->boundsH = lineHeight * static_cast<float>(usedLines);
        facade->pixelBoundsW = hasInk ? inkRight - inkLeft : 0.f;
        facade->pixelBoundsH = hasInk ? inkBottom - inkTop : 0.f;
    } else {
        // init(): the ink box of the whole string, grown by one pixel at the
        // top and one at the bottom, exactly as GlyphVector.java does.
        //
        // Android's Paint.getTextBounds() is BASELINE RELATIVE: bounds.top is
        // the distance from the baseline UP to the ink (negative) and
        // bounds.bottom the distance DOWN to the ink (positive). The loop
        // above works in paragraph-box coordinates, where the first line's
        // baseline sits at metrics.ascent, so the baseline has to be taken
        // back off here.
        //
        // The Java then does:
        //     rect.top--;  i = rect.bottom + 1;  rect.bottom = i;
        //     offsetX = -rect.left;  offsetY = -i;
        //     boundsW = rect.width();  boundsH = rect.height();
        // so offsetY is -(descent + 1), NOT -(baseline + descent + 1). The
        // port measured the paragraph-box bottom instead, which put offsetY
        // one whole ASCENT away from the Java's value -- a 124 px shift for a
        // 175 px font, which moves the label off the widget it belongs to.
        const float baseline = metrics.ascent;
        const float left = hasInk ? inkLeft : 0.f;
        const float top = hasInk ? inkTop - baseline : 0.f;
        const float bottom = hasInk ? inkBottom - baseline : 0.f;
        const float grownTop = top - 1.f;
        const float grownBottom = bottom + 1.f;
        facade->numLines = 1;
        facade->offsetX = -left;
        facade->offsetY = -grownBottom;
        facade->boundsW = hasInk ? inkRight - inkLeft : 0.f;
        facade->boundsH = grownBottom - grownTop;
        facade->pixelBoundsW = facade->boundsW;
        facade->pixelBoundsH = facade->boundsH;
    }

    // The raster. The texture is a power of two, as the Java's is, and the
    // text is drawn into its top-left corner.
    const int textureWidth =
        nextPowerOfTwo(static_cast<int>(facade->boundsW + 0.5f));
    const int textureHeight =
        nextPowerOfTwo(static_cast<int>(facade->boundsH + 0.5f));

    // Keep the text, the font parameters and the layout, so that
    // createTexture() can rasterise exactly what was measured. The Java does
    // the same: createTexture() reads m_text, m_paint, m_layout and m_bounds.
    RenderState* state = acquireState(self);
    if (state != nullptr) {
        const size_t needed = textLen + 1;
        if (state->text == nullptr || state->textCap < needed) {
            const size_t allocCap = needed < 64 ? 64 : needed;
            char* copy = static_cast<char*>(realloc(state->text, allocCap));
            if (copy != nullptr) {
                state->text = copy;
                state->textCap = allocCap;
            }
        }
        if (state->text != nullptr && state->textCap >= needed) {
            memcpy(state->text, text, textLen);
            state->text[textLen] = '\0';
            state->textLen = textLen;
        }
        state->sizePx = request.sizePx;
        state->widthScale = request.widthScale;
        state->bold = request.bold;
        snprintf(state->fontPath, sizeof(state->fontPath), "%s", request.path);
        state->layout = layout;
        state->hasLayout = true;
        state->plan.paragraph = paragraph;
        state->plan.lineHeight = lineHeight;
        state->plan.ascent = metrics.ascent;
        state->plan.boundsLeft = boundsLeft;
        state->plan.pixelTopOffset = hasInk ? inkTop : 0.f;
        state->plan.singleOriginX = facade->offsetX;
        // drawText(str, -rect.left, -rect.top, paint): the BASELINE goes at
        // -rect.top in the bitmap, and rect.top is the baseline-relative ink
        // top MINUS one (the Java grows the box by a pixel at the top).
        //
        // The baseline-relative ink top is inkTop - ascent, because inkTop
        // above is the paragraph-box coordinate. Using the paragraph-box
        // value here put the baseline 123 px ABOVE the texture for a 175 px
        // font, and every row of the glyph was clipped away: the texture was
        // uploaded with no ink in it at all.
        state->plan.singleOriginY = 1.f - (hasInk ? inkTop - metrics.ascent : 0.f);
        state->plan.textureWidth = textureWidth;
        state->plan.textureHeight = textureHeight;
        state->plan.usedLines = usedLines;
        // The metrics the guest will read back describe the text THIS state
        // rasterises, so they are kept with it.
        state->published.offsetX = facade->offsetX;
        state->published.offsetY = facade->offsetY;
        state->published.boundsW = facade->boundsW;
        state->published.boundsH = facade->boundsH;
        state->published.pixelBoundsW = facade->pixelBoundsW;
        state->published.pixelBoundsH = facade->pixelBoundsH;
        state->published.numLines = facade->numLines;
    }

    // The Java's init() does NOT create the texture: createTexture() does,
    // and until then texId is still the field's initial value. The guest
    // reads texId back right after init() (guest 0x12a761c), so answering a
    // real texture id here would be a visible difference from the game.
    facade->texId = -1;
    facade->texWidth = 0;
    facade->texHeight = 0;

    mutexUnlock(&g_glyphMutex);
    noteGlyphVector(paragraph ? "initWithParagraph" : "init", facade, textLen, request.sizePx, text);
    if (paragraph) {
        // The guest's own layout arguments, and what came out of them. This
        // is the line that says whether the wrap width the guest asked for
        // is the wrap width the port laid out with.
        noteParagraph(wrapWidth, maxHeight, breakStyle, alignment,
                      spec.wrap,
                      layout.lineCount, static_cast<size_t>(facade->numLines),
                      facade->boundsW, facade->boundsH, request.sizePx,
                      request.widthScale, textLen, text);
    }
}

// WHY A createTexture() CALL REFUSED TO MAKE A TEXTURE.
//
// "The paragraph is invisible on screen" and "the paragraph was never
// rasterised" are different bugs, and the difference is not visible in a
// screenshot. The port used to answer 0 with nothing said, so 3905 failed
// calls looked exactly like 3905 calls that had nothing to say.
//
// Each reason is counted, and the first time it happens -- and then every
// 64th time -- it is logged with the running count, so a run that fails
// thousands of times does not write thousands of lines.
enum TexFail {
    kTexFailNoFacade = 0,
    kTexFailNoState,
    kTexFailNoLayout,
    kTexFailNoText,
    kTexFailNoLibrary,
    kTexFailNoFace,
    kTexFailBadSize,
    kTexFailNoCoverage,
    kTexFailNoTexels,
    kTexFailNoGlTexture,
    kTexFailCount,
};

const char* texFailName(int reason) {
    switch (reason) {
        case kTexFailNoFacade: return "no-facade";
        case kTexFailNoState: return "no-state";
        case kTexFailNoLayout: return "no-layout";
        case kTexFailNoText: return "no-text";
        case kTexFailNoLibrary: return "no-library";
        case kTexFailNoFace: return "no-face";
        case kTexFailBadSize: return "bad-size";
        case kTexFailNoCoverage: return "no-coverage-buffer";
        case kTexFailNoTexels: return "no-texel-buffer";
        case kTexFailNoGlTexture: return "glGenTextures-failed";
        default: return "unknown";
    }
}

unsigned g_texFailCounts[kTexFailCount] = {0};
bool g_texFailSeen[kTexFailCount] = {0};

void noteTextureFailure(int reason, const char* detail) {
    if (reason < 0 || reason >= kTexFailCount) {
        return;
    }
    const unsigned count = ++g_texFailCounts[reason];
    if (g_texFailSeen[reason] && (count % 64u) != 0u) {
        return;
    }
    g_texFailSeen[reason] = true;
    char text[384];
    snprintf(text, sizeof(text), "reason=%s count=%u %s", texFailName(reason), count,
             detail != nullptr ? detail : "");
    rr3::guestViewWideLog("glyph-tex-fail", 0, 0, text);
}

// Rasterises the measured layout and uploads it as a GL texture.
//
// This is the Java's createTexture(): a power-of-two texture holding the
// text, with the coverage in the alpha channel. It reads the layout the
// init call measured, exactly as the Java reads m_layout and m_bounds.
//
// The caller holds g_glyphMutex: the FreeType face and the shared raster
// buffers are not thread-safe.
bool uploadTexture(uintptr_t self) {
    GlyphVectorFacade* facade = facadeFor(self);
    if (facade == nullptr) {
        noteTextureFailure(kTexFailNoFacade, "the object has no GlyphVector facade");
        return false;
    }
    RenderState* state = stateFor(self);
    if (state == nullptr) {
        noteTextureFailure(kTexFailNoState,
                           "no state for this object: the layout was evicted");
        return false;
    }
    if (!state->hasLayout) {
        noteTextureFailure(kTexFailNoLayout,
                           "the state has no layout: init() never measured this one");
        return false;
    }
    if (state->text == nullptr) {
        noteTextureFailure(kTexFailNoText, "the measured text was not kept");
        return false;
    }
    if (g_library == nullptr) {
        noteTextureFailure(kTexFailNoLibrary, "FreeType is not loaded");
        return false;
    }
    FT_Face face = openFaceFor(state->fontPath, state->bold);
    if (face == nullptr) {
        noteTextureFailure(kTexFailNoFace, state->fontPath);
        return false;
    }
    {
        const FT_Error sizeError = sizeFace(face, state->sizePx);
        noteFace(state->fontPath, face, 0, state->sizePx, sizeError);
    }
    FT_Face fallback = isArtFace(face) ? nullptr : cjkFace();
    if (fallback != nullptr) {
        const FT_Error sizeError = sizeFace(fallback, state->sizePx);
        noteFace(kCjkFacePath, fallback, 0, state->sizePx, sizeError);
    }

    const RenderPlan& plan = state->plan;
    const int textureWidth = plan.textureWidth;
    const int textureHeight = plan.textureHeight;
    if (textureWidth <= 0 || textureHeight <= 0) {
        char detail[128];
        snprintf(detail, sizeof(detail), "planned texture=%dx%d",
                 textureWidth, textureHeight);
        noteTextureFailure(kTexFailBadSize, detail);
        return false;
    }
    uint8_t* coverage =
        growBuffer(g_coverage, g_coverageCapacity,
                   static_cast<size_t>(textureWidth) * static_cast<size_t>(textureHeight));
    if (coverage == nullptr) {
        noteTextureFailure(kTexFailNoCoverage, "the coverage buffer could not grow");
        return false;
    }
    if (plan.paragraph) {
        // The layout is drawn with the paragraph origin at
        // (boundsLeft, pixelTopOffset); pixelTopOffset is the ink top of the
        // first line, so the ink starts at the top of the texture.
        for (size_t l = 0; l < plan.usedLines; ++l) {
            const Line& line = state->layout.lines[l];
            const float baseline = static_cast<float>(l) * plan.lineHeight +
                                   plan.ascent - plan.pixelTopOffset;
            rasterizeLine(face, fallback, state->sizePx, state->text + line.start,
                          line.end - line.start, state->widthScale,
                          line.left - plan.boundsLeft, baseline, textureWidth,
                          textureHeight, coverage, l == 0);
        }
    } else {
        // drawText(str, -rect.left, -rect.top, paint): the baseline sits one
        // pixel below the top of the grown ink box, and the pen starts at
        // -rect.left.
        rasterizeLine(face, fallback, state->sizePx, state->text, state->textLen,
                      state->widthScale, plan.singleOriginX, plan.singleOriginY,
                      textureWidth, textureHeight, coverage, true);
    }

    // White with the coverage in the alpha channel, which is what the ARGB_4444
    // bitmap the Java builds amounts to.
    GLuint texture = 0;
    ::glGenTextures(1, &texture);
    if (texture == 0) {
        facade->texId = -1;
        noteTextureFailure(kTexFailNoGlTexture, "glGenTextures returned 0");
        return false;
    }
    uint8_t* texels =
        growBuffer(g_texels, g_texelCapacity,
                   static_cast<size_t>(textureWidth) * static_cast<size_t>(textureHeight) * 4);
    if (texels == nullptr) {
        ::glDeleteTextures(1, &texture);
        facade->texId = -1;
        noteTextureFailure(kTexFailNoTexels, "the RGBA texel buffer could not grow");
        return false;
    }
    const size_t pixels =
        static_cast<size_t>(textureWidth) * static_cast<size_t>(textureHeight);
    // The texture is BLACK where there is no ink, and white where there is.
    //
    // The Java's bitmap is created with eraseColor(argb(0,0,0,0)) and then
    // the text is drawn with a white paint, so the empty pixels are BLACK
    // with alpha 0 and the drawn pixels are WHITE with the coverage in the
    // alpha. The guest's text shader reads the RGB, so a texture that is
    // white everywhere draws a solid white block instead of the glyphs --
    // which is exactly what the first runs showed.
    size_t inked = 0;
    for (size_t p = 0; p < pixels; ++p) {
        const uint8_t alpha = coverage[p];
        const uint8_t white = alpha != 0 ? 255 : 0;
        texels[p * 4 + 0] = white;
        texels[p * 4 + 1] = white;
        texels[p * 4 + 2] = white;
        texels[p * 4 + 3] = alpha;
        if (alpha != 0) {
            ++inked;
        }
    }
    if (inked == 0) {
        rr3::guestViewWideLog("glyph-blank", 0, 0,
                               "texture has NO ink: the raster produced an empty "
                               "coverage map");
    } else if (inked == pixels) {
        rr3::guestViewWideLog("glyph-blank", 0, 0,
                               "texture is FULLY covered: the raster filled the "
                               "whole bitmap");
    }
    {
        static char lastTexKey[48] = {0};
        char texKey[48];
        snprintf(texKey, sizeof(texKey), "%dx%d", textureWidth, textureHeight);
        if (strcmp(lastTexKey, texKey) != 0) {
            snprintf(lastTexKey, sizeof(lastTexKey), "%s", texKey);
            if (rr3::gfxPerCallLog()) {
                char details[160];
                snprintf(details, sizeof(details),
                         "texture=%s inked=%zu of %zu (%.1f%%) texId=%d",
                         texKey, inked, pixels,
                         pixels != 0 ? 100.0 * static_cast<double>(inked) /
                                           static_cast<double>(pixels)
                                     : 0.0,
                         static_cast<int>(texture));
                rr3::guestViewWideLog("glyph-tex", 0, 0, details);
            }
        }
    }
    ::glBindTexture(GL_TEXTURE_2D, texture);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    ::glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, textureWidth, textureHeight, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, texels);
    facade->texId = static_cast<int32_t>(texture);
    facade->texWidth = textureWidth;
    facade->texHeight = textureHeight;
    // The metrics the guest reads back when it draws the texture MUST describe
    // the texture it is drawing: the guest turns pixelBoundsH into the source
    // rectangle (v = pixelBoundsH/texHeight*16384), so a stale height makes the
    // guest sample the top slice of the raster and the glyphs come out cut
    // in half. They are published from the state that produced the raster, so
    // they can never be another string's.
    facade->offsetX = state->published.offsetX;
    facade->offsetY = state->published.offsetY;
    facade->boundsW = state->published.boundsW;
    facade->boundsH = state->published.boundsH;
    facade->pixelBoundsW = state->published.pixelBoundsW;
    facade->pixelBoundsH = state->published.pixelBoundsH;
    facade->numLines = state->published.numLines;
    // Tell the text-draw probe which texture is the label texture, so it can
    // tell the label's draw apart from the game's other 40,000 draws.
    rr3::gfxTextProbeNoteTexture(texture, textureWidth, textureHeight);
    return true;
}

// The ManagedMethod entry points.
//
// The argument types are the JNI ones, so the array-form dispatcher can read
// them out of the jvalue array the bridge builds from the guest's own
// variadic block.

void gv_init(JNIEnv*, jobject self, jobject font, jstring text) {
    const char* utf8 = rr3::glyphStringText(reinterpret_cast<uintptr_t>(text));
    renderText(reinterpret_cast<uintptr_t>(self),
               reinterpret_cast<uintptr_t>(font), utf8, strlen(utf8), 0.f, 0.f, 0,
               0, false);
}

void gv_initWithParagraph(JNIEnv*, jobject self, jobject font, jstring text,
                           jfloat wrapWidth, jfloat maxHeight, jint breakStyle,
                           jint alignment) {
    const char* utf8 = rr3::glyphStringText(reinterpret_cast<uintptr_t>(text));
    renderText(reinterpret_cast<uintptr_t>(self),
               reinterpret_cast<uintptr_t>(font), utf8, strlen(utf8), wrapWidth,
               maxHeight, breakStyle, alignment, true);
}

jboolean gv_createTexture(JNIEnv*, jobject self) {
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    mutexLock(&g_glyphMutex);
    const bool ok = uploadTexture(object);
    GlyphVectorFacade* facade = facadeFor(object);
    mutexUnlock(&g_glyphMutex);
    if (ok && facade != nullptr) {
        noteGlyphVector("createTexture", facade, 0, 0.f, "");
    }
    return ok ? 1 : 0;
}

jboolean gv_renderToTexture(JNIEnv*, jobject self, jint texId, jint width,
                             jint height, jfloat scale) {
    GlyphVectorFacade* facade = facadeFor(reinterpret_cast<uintptr_t>(self));
    if (facade == nullptr || texId <= 0 || width <= 0 || height <= 0) {
        return 0;
    }
    mutexLock(&g_glyphMutex);
    RenderState* state = stateFor(reinterpret_cast<uintptr_t>(self));
    if (state == nullptr || state->text == nullptr) {
        mutexUnlock(&g_glyphMutex);
        return 0;
    }
    const int w = static_cast<int>(width);
    const int h = static_cast<int>(height);
    uint8_t* coverage =
        growBuffer(g_coverage, g_coverageCapacity,
                   static_cast<size_t>(w) * static_cast<size_t>(h));
    if (coverage == nullptr) {
        mutexUnlock(&g_glyphMutex);
        return 0;
    }
    FT_Face face = nullptr;
    FT_Face fallback = nullptr;
    // The guest's scale factor.  High-res customisation decal textures
    // (1024/2048 px) can pass large scales (> 64.0) for small-point vinyl
    // vectors, so accept any positive finite scale up to 1024.0.
    const float f =
        (scale > 0.f && scale <= 1024.f && isfinite(scale)) ? scale : 1.f;
    if (g_library != nullptr) {
        face = openFaceFor(state->fontPath, state->bold);
        if (face != nullptr) {
            // THE GUEST'S OWN CONTRACT, VERBATIM (GlyphVector.java:356-367):
            //
            //     canvas.translate(0.0f, h);
            //     canvas.scale(1.0f, -1.0f);
            //     float fWidth = (w - (this.m_bounds.width() * f)) * 0.5f;
            //     canvas.translate(fWidth - (rect.left * f),
            //                      ((h - (rect.height() * f)) * 0.5f) - (rect.top * f));
            //     canvas.scale(f, f);
            //     canvas.drawText(this.m_text, 0.0f, 0.0f, this.m_paint);
            //     GLUtils.texSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bitmap,
            //                           GL_LUMINANCE (6409), GL_UNSIGNED_BYTE (5121));
            const float scaledSize = state->sizePx * f;
            const FT_Error sizeError = sizeFace(face, scaledSize);
            noteFace(state->fontPath, face, 0, scaledSize, sizeError);
            fallback = isArtFace(face) ? nullptr : cjkFace();
            if (fallback != nullptr && fallback != face) {
                const FT_Error fallbackSizeError = sizeFace(fallback, scaledSize);
                noteFace(kCjkFacePath, fallback, 0, scaledSize, fallbackSizeError);
            }
        }
    }
    if (face == nullptr) {
        mutexUnlock(&g_glyphMutex);
        return 0;
    }
    // Centre by ink box exactly as GlyphVector.java:359-362:
    //   rect.left = -facade->offsetX
    //   rect.top  = -facade->offsetY - facade->boundsH  (negative: above baseline)
    //   penX      = (w - boundsW * f) * 0.5f - rect.left * f
    //   baselineY = (h - boundsH * f) * 0.5f - rect.top  * f
    const float inkW = facade->boundsW * f;
    const float inkH = facade->boundsH * f;
    const float inkLeft = (static_cast<float>(w) - inkW) * 0.5f;
    const float penX = inkLeft + facade->offsetX * f;
    const float rectTop = -facade->offsetY - facade->boundsH;
    const float baselineY =
        (static_cast<float>(h) - inkH) * 0.5f - rectTop * f;
    rasterizeLine(face, fallback, state->sizePx * f, state->text, state->textLen,
                  state->widthScale, penX, baselineY, w, h, coverage, true);

    // Match GlyphVector.java:357-358 (canvas.translate(0, h); canvas.scale(1, -1);)
    // by flipping the rasterized coverage rows vertically before upload.
    for (int y = 0; y < h / 2; ++y) {
        uint8_t* topRow = coverage + static_cast<size_t>(y) * static_cast<size_t>(w);
        uint8_t* botRow =
            coverage + static_cast<size_t>(h - 1 - y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x) {
            const uint8_t tmp = topRow[x];
            topRow[x] = botRow[x];
            botRow[x] = tmp;
        }
    }

    size_t inkedPixels = 0;
    const size_t totalPixels = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < totalPixels; ++i) {
        if (coverage[i] != 0) {
            ++inkedPixels;
        }
    }

    ::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texId));
    ::glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    // Match GlyphVector.java:367 (6409 = GL_LUMINANCE, 5121 = GL_UNSIGNED_BYTE)
    // and RR3's BAKE_DECAL_* fragment shaders, which sample decalTexture.r.
    ::glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_LUMINANCE,
                      GL_UNSIGNED_BYTE, coverage);
    const GLenum glErr = ::glGetError();
    {
        char details[320];
        char preview[48];
        size_t n = 0;
        for (size_t i = 0; i < state->textLen && n + 1 < sizeof(preview); ++i) {
            const unsigned char c = static_cast<unsigned char>(state->text[i]);
            preview[n++] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '?';
        }
        preview[n] = '\0';
        snprintf(details, sizeof(details),
                 "texId=%d w=%d h=%d scale=%.4f size=%.1f scaledSize=%.1f "
                 "boundsW=%.1f boundsH=%.1f inkW=%.1f inkH=%.1f penX=%.1f "
                 "baselineY=%.1f inked=%zu glerr=0x%x face=%s textLen=%u text=\"%s\"",
                 static_cast<int>(texId), w, h, f, state->sizePx,
                 state->sizePx * f, facade->boundsW, facade->boundsH, inkW, inkH,
                 penX, baselineY, inkedPixels, static_cast<unsigned>(glErr),
                 basenameOf(facePath(face)), static_cast<unsigned>(state->textLen),
                 preview);
        rr3::guestViewWideLog("glyph-rtt", 0, 0, details);
    }
    // Restore the shared faces for the next caller.
    sizeFace(face, state->sizePx);
    if (fallback != nullptr && fallback != face) {
        sizeFace(fallback, state->sizePx);
    }
    mutexUnlock(&g_glyphMutex);
    return 1;
}

const ManagedMethod g_glyphVectorMethods[] = {
    ManagedMethod::Register<&gv_init>(ClassGlyphVector, "init",
                                       "(Lcom/firemint/realracing/Font;Ljava/lang/String;)V"),
    ManagedMethod::Register<&gv_initWithParagraph>(ClassGlyphVector,
                                                    "initWithParagraph",
                                                    "(Lcom/firemint/realracing/Font;Ljava/lang/String;FFII)V"),
    ManagedMethod::Register<&gv_createTexture>(ClassGlyphVector, "createTexture",
                                               "()Z"),
    ManagedMethod::Register<&gv_renderToTexture>(ClassGlyphVector,
                                                  "renderToTexture", "(IIIF)Z"),
    {NULL},
};

}  // namespace
}  // namespace glyphvector

// The Class the ManagedMethod table refers to. Only its address is taken by
// the table, so the static initialisation order does not matter.
Class ClassGlyphVector = {
    .classpath = "com/firemint/realracing/GlyphVector",
    .classname = "GlyphVector",
    .managed_methods = glyphvector::g_glyphVectorMethods,
    .native_methods = {NULL},
    .fields = {NULL},
    .instance_size = sizeof(GlyphVectorFacade),
};

namespace glyphvector {
namespace {

const int g_glyphVectorRegistered =
    ClassRegistry::register_class(ClassGlyphVector);

}  // namespace

bool onNewObject(uintptr_t classHandle, uintptr_t object) {
    if (classHandle == 0 || object == 0) {
        return false;
    }
    if (!isGlyphVectorClass(classHandle)) {
        return false;
    }
    mutexLock(&g_glyphMutex);
    discardState(object);
    mutexUnlock(&g_glyphMutex);
    GlyphVectorFacade* facade = reinterpret_cast<GlyphVectorFacade*>(object);
    memset(facade, 0, sizeof(*facade));
    facade->magic = kGlyphVectorMagic;
    facade->stateIndex = -1;
    facade->texId = -1;
    return true;
}

void onDeleteObject(uintptr_t object) {
    if (object == 0) {
        return;
    }
    mutexLock(&g_glyphMutex);
    releaseState(object);
    mutexUnlock(&g_glyphMutex);
}

bool readIntField(uintptr_t object, const char* name, int32_t* out) {
    const GlyphVectorFacade* facade = facadeFor(object);
    if (facade == nullptr || name == nullptr || out == nullptr) {
        return false;
    }
    if (strcmp(name, "texId") == 0) {
        *out = facade->texId;
        return true;
    }
    if (strcmp(name, "texWidth") == 0) {
        *out = facade->texWidth;
        return true;
    }
    if (strcmp(name, "texHeight") == 0) {
        *out = facade->texHeight;
        return true;
    }
    if (strcmp(name, "numLines") == 0) {
        *out = facade->numLines;
        return true;
    }
    return false;
}

bool readFloatField(uintptr_t object, const char* name, float* out) {
    const GlyphVectorFacade* facade = facadeFor(object);
    if (facade == nullptr || name == nullptr || out == nullptr) {
        return false;
    }
    if (strcmp(name, "offsetX") == 0) {
        *out = facade->offsetX;
        return true;
    }
    if (strcmp(name, "offsetY") == 0) {
        *out = facade->offsetY;
        return true;
    }
    if (strcmp(name, "boundsW") == 0) {
        *out = facade->boundsW;
        return true;
    }
    if (strcmp(name, "boundsH") == 0) {
        *out = facade->boundsH;
        return true;
    }
    if (strcmp(name, "pixelBoundsW") == 0) {
        *out = facade->pixelBoundsW;
        return true;
    }
    if (strcmp(name, "pixelBoundsH") == 0) {
        *out = facade->pixelBoundsH;
        return true;
    }
    return false;
}

bool isGlyphVectorClass(uintptr_t classHandle) {
    if (classHandle == 0) {
        return false;
    }
    const char* name = rr3::glyphClassName(classHandle);
    if (name == nullptr) {
        return false;
    }
    const char* leaf = name;
    for (const char* p = name; *p != '\0'; ++p) {
        if (*p == '/') {
            leaf = p + 1;
        }
    }
    return strcmp(leaf, "GlyphVector") == 0;
}

void fontRequest(uintptr_t fontHandle, FontRequest* out) {
    if (out == nullptr) {
        return;
    }
    out->sizePx = 48.f;
    out->widthScale = 1.f;
    out->bold = false;
    out->path[0] = '\0';
    if (fontHandle == 0) {
        return;
    }
    // The bridge captured the real Font.init arguments; see the Font table
    // in jni_bridge.cpp.
    rr3::glyphFontRequest(fontHandle, &out->sizePx, &out->widthScale, &out->bold,
                     out->path, sizeof(out->path));
    if (!(out->widthScale > 0.f) || !isfinite(out->widthScale)) {
        out->widthScale = 1.f;
    }
}

// The metrics of the face the guest named, at the size it asked for.
//
// This is Font.init()'s Paint.getFontMetrics(), in the convention Font.java
// stores it in (the signs are spelled out in glyph_vector.h).  The face is the
// one the guest NAMED -- the same face the paragraph is measured with -- so
// the guest's layout and the paragraph agree on how tall the font is.
//
// It is measured from the PRIMARY typeface only.  On Android the CJK glyphs
// come from the system's fallback font, but Paint.getFontMetrics() still
// reports the primary typeface's metrics, and so does this.
bool fontMetricsFor(const char* path, bool bold, float sizePx, FontMetrics* out) {
    if (out == nullptr) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (sizePx <= 0.f) {
        return false;
    }
    mutexLock(&g_glyphMutex);
    if (g_library == nullptr && FT_Init_FreeType(&g_library) != 0) {
        g_library = nullptr;
    }
    FT_Face face = nullptr;
    if (g_library != nullptr) {
        face = openFaceFor(path, bold);
        if (face != nullptr) {
            sizeFace(face, sizePx);
        }
    }
    bool ok = false;
    if (face != nullptr && face->size != nullptr) {
        const Metrics m = metricsOf(face);
        out->ascent = m.ascent;    // Font.java:82  -fm.ascent  -> positive
        out->descent = m.descent;  // Font.java:84   fm.descent -> positive
        out->height = m.ascent + m.descent;  // Font.java:85
        out->top = m.ascent;       // Font.java:86  -fm.top     -> positive
        out->bottom = m.descent;   // Font.java:87   fm.bottom  -> positive
        out->leading = m.leading;  // Font.java:88
        ok = true;
    }
    mutexUnlock(&g_glyphMutex);
    return ok;
}

bool measureSingleGlyph(const char* path, bool bold, float sizePx,
                        float widthScale, uint32_t codepoint,
                        SingleGlyphMetrics* out) {
    if (out == nullptr || !(sizePx > 0.f) || !isfinite(sizePx)) {
        return false;
    }
    if (!(widthScale > 0.f) || !isfinite(widthScale)) {
        widthScale = 1.f;
    }
    memset(out, 0, sizeof(*out));
    mutexLock(&g_glyphMutex);
    if (g_library == nullptr && FT_Init_FreeType(&g_library) != 0) {
        g_library = nullptr;
    }
    if (g_library == nullptr) {
        mutexUnlock(&g_glyphMutex);
        return false;
    }
    FT_Face face = openFaceFor(path, bold);
    if (face == nullptr) {
        mutexUnlock(&g_glyphMutex);
        return false;
    }
    FT_Face fallback = isArtFace(face) ? nullptr : cjkFace();
    const GlyphMetricEntry& gm =
        resolveGlyphMetrics(face, fallback, sizePx, codepoint);
    if (gm.hasBitmap) {
        const float rectLeft =
            floorf(static_cast<float>(gm.bitmapLeft) * widthScale);
        const float rectRight =
            ceilf(static_cast<float>(gm.bitmapLeft + gm.bitmapWidth) * widthScale);
        const float rectTop = -static_cast<float>(gm.bitmapTop);
        const float rectBottom =
            static_cast<float>(gm.bitmapRows) - static_cast<float>(gm.bitmapTop);
        out->offX = rectLeft;
        out->offY = -rectTop;
        out->width = rectRight - rectLeft;
        out->height = rectBottom - rectTop;
    } else {
        out->offX = 0.f;
        out->offY = 0.f;
        out->width = 0.f;
        out->height = 0.f;
    }
    out->advance = gm.advance * widthScale;
    mutexUnlock(&g_glyphMutex);
    return true;
}

bool rasterizeSingleGlyph(const char* path, bool bold, float sizePx,
                          float widthScale, uint32_t codepoint,
                          float offsetX, float offsetY, float stroke,
                          int32_t outline, bool dynamic,
                          SingleGlyphAllocFn allocFn, void* allocCtx,
                          SingleGlyphBitmap* out) {
    (void)dynamic;
    if (out == nullptr || allocFn == nullptr || !(sizePx > 0.f) ||
        !isfinite(sizePx)) {
        return false;
    }
    if (!(widthScale > 0.f) || !isfinite(widthScale)) {
        widthScale = 1.f;
    }
    if (!isfinite(offsetX)) offsetX = 0.f;
    if (!isfinite(offsetY)) offsetY = 0.f;
    if (!isfinite(stroke) || stroke < 0.f) {
        stroke = 0.f;
    } else if (stroke > 32.f) {
        stroke = 32.f;
    }
    memset(out, 0, sizeof(*out));

    mutexLock(&g_glyphMutex);
    if (g_library == nullptr && FT_Init_FreeType(&g_library) != 0) {
        g_library = nullptr;
    }
    if (g_library == nullptr) {
        mutexUnlock(&g_glyphMutex);
        return false;
    }
    FT_Face face = openFaceFor(path, bold);
    if (face == nullptr) {
        mutexUnlock(&g_glyphMutex);
        return false;
    }
    FT_Face fallback = isArtFace(face) ? nullptr : cjkFace();
    const GlyphMetricEntry& gm =
        resolveGlyphMetrics(face, fallback, sizePx, codepoint);

    float rectLeft = 0.f;
    float rectRight = 0.f;
    float rectTop = 0.f;
    float rectBottom = 0.f;
    if (gm.hasBitmap) {
        rectLeft = floorf(static_cast<float>(gm.bitmapLeft) * widthScale);
        rectRight =
            ceilf(static_cast<float>(gm.bitmapLeft + gm.bitmapWidth) * widthScale);
        rectTop = -static_cast<float>(gm.bitmapTop);
        rectBottom =
            static_cast<float>(gm.bitmapRows) - static_cast<float>(gm.bitmapTop);
    }

    const float pad = (outline == 1 || outline == 3) ? (1.0f + stroke) : 1.0f;
    const float f5 = -offsetY;
    const float fFloor = floorf((rectLeft + offsetX) - pad);
    const float fCeil = ceilf(rectRight + offsetX + pad);
    const float fFloor2 = floorf((rectTop + f5) - pad);
    const float fCeil2 = ceilf(rectBottom + f5 + pad);

    int32_t bmpW = static_cast<int32_t>(fCeil - fFloor);
    int32_t bmpH = static_cast<int32_t>(fCeil2 - fFloor2);
    if (bmpW < 1) bmpW = 1;
    if (bmpH < 1) bmpH = 1;
    if (bmpW > 2048) bmpW = 2048;
    if (bmpH > 2048) bmpH = 2048;
    const int32_t byteCount = bmpW * bmpH;

    uint8_t* dst = allocFn(allocCtx, byteCount);
    if (dst == nullptr) {
        mutexUnlock(&g_glyphMutex);
        return false;
    }
    memset(dst, 0, static_cast<size_t>(byteCount));

    if (gm.hasBitmap && gm.resolvedFace != nullptr) {
        sizeFace(gm.resolvedFace, sizePx);
        if (FT_Load_Glyph(gm.resolvedFace, gm.glyphIndex,
                          FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) == 0) {
            const FT_GlyphSlot slot = gm.resolvedFace->glyph;
            if (slot->format == FT_GLYPH_FORMAT_BITMAP &&
                slot->bitmap.width > 0 && slot->bitmap.rows > 0) {
                const float penX = offsetX - fFloor;
                const int baselineY = static_cast<int>((f5 - fFloor2) + 0.5f);
                const float left = penX + slot->bitmap_left * widthScale;
                const int top = baselineY - slot->bitmap_top;
                const int rows = static_cast<int>(slot->bitmap.rows);
                const int cols = static_cast<int>(slot->bitmap.width);
                const int pitch = slot->bitmap.pitch;
                for (int row = 0; row < rows; ++row) {
                    const int y = top + row;
                    if (y < 0 || y >= bmpH) {
                        continue;
                    }
                    const unsigned char* src =
                        pitch >= 0
                            ? slot->bitmap.buffer + static_cast<size_t>(row) * pitch
                            : slot->bitmap.buffer +
                                  static_cast<size_t>(rows - 1 - row) *
                                      static_cast<size_t>(-pitch);
                    uint8_t* dstRow = dst + static_cast<size_t>(y) * bmpW;
                    if (widthScale != 1.f) {
                        blitScaledGlyphRow(src, cols, dstRow, bmpW, left, widthScale);
                        continue;
                    }
                    const int firstX = static_cast<int>(left + 0.5f);
                    for (int col = 0; col < cols; ++col) {
                        const int x = firstX + col;
                        if (x < 0 || x >= bmpW) {
                            continue;
                        }
                        if (src[col] > dstRow[x]) {
                            dstRow[x] = src[col];
                        }
                    }
                }
            }
        }
    }

    out->left = static_cast<int32_t>(fFloor);
    out->top = -static_cast<int32_t>(fFloor2);
    out->width = bmpW;
    out->height = bmpH;
    out->pitch = bmpW;
    out->byteCount = byteCount;
    mutexUnlock(&g_glyphMutex);
    return true;
}

void initSharedFonts() {
    mutexLock(&g_glyphMutex);
    probeSharedFontDataLocked();
    mutexUnlock(&g_glyphMutex);
}

}  // namespace glyphvector
