#include "rr3/live_dash_hud.hpp"

#include "rr3/mod_manager.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/timetrial_mode.hpp"

#include <switch.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rr3 {
namespace {

constexpr const char* kDashLogPath =
    "sdmc:/switch/rr3-native-rehost.guest-view.log";

constexpr int kMaxDashW = 512;
constexpr int kMaxDashH = 256;

enum class DashStyle : uint8_t {
    Race = 0,   // GT3 / LMH / LMDh / TCR (MoTeC / Bosch DDU style)
    F1 = 1,     // Open-wheel Formula (Ferrari F2004 / F1 steering wheel)
    Street = 2, // Modern digital cluster (Temerario / SU7 Ultra / Lynk)
    Wide = 3    // Ultra-wide dual-panel cluster flanking a central tach pod (Porsche 992)
};

struct DashHudConfig {
    bool valid{false};
    bool isEv{false};
    char carId[64]{};
    int atlasW{2048};
    int atlasH{2048};
    int rectX{0};
    int rectY{0};
    int rectW{512};
    int rectH{256};
    uint8_t orient{0};  // bit0=flipX, bit1=flipY, bit2=swapXY
    DashStyle style{DashStyle::Race};
    int maxRpm{8500};
    float topSpeedKmh{310.0f};
    int gears{6};
    float gearFracs[9]{};
    int gearFracCount{0};
    uint64_t hashM0{0};
    uint64_t hashM1{0};
};

struct LatchedDashTex {
    GLuint texId{0};
    GLenum internalformat{0x83F0u};
    int uploadedW{0};
    int uploadedH{0};
    int maxMipLevel{0};
    bool loggedFirstUpload{false};
};

Mutex g_dashMutex = 0;
DashHudConfig g_cfg{};
char g_lastLoadedCarId[64]{};
LatchedDashTex g_latched{};

// Pre-allocated static scratch buffers (zero heap allocations on render loop).
uint8_t g_canvasRgba[kMaxDashW * kMaxDashH * 4]{};
uint8_t g_orientedRgba[kMaxDashW * kMaxDashH * 4]{};
uint8_t g_mipRgbaA[(kMaxDashW / 2) * (kMaxDashH / 2) * 4]{};
uint8_t g_mipRgbaB[(kMaxDashW / 4) * (kMaxDashH / 4) * 4]{};
uint8_t g_dxtScratch[(kMaxDashW / 4) * (kMaxDashH / 4) * 8]{};

// Smoothed engine/gear synthesizer state (render-thread only).
uint64_t g_lastUpdateTick = 0;
float g_prevSpeedKph = 0.0f;
float g_smoothAccel = 0.0f;  // km/h per second
float g_smoothRpm = 1200.0f;
int g_curGear = 1;
uint32_t g_animPhase = 0;
bool g_wasInRace = false;
bool g_didInitialRaceUpload = false;
int g_lastUploadSpdInt = -1;
int g_lastUploadGear = -99;
int g_lastUploadRpmBucket = -1;
int g_lastUploadLapTenths = -1;

// 64-bit FNV-1a over (width, height, first min(512, imageSize) bytes of DXT1 payload).
// Matches Python ac_to_rr3_car.py _compute_dds_mip_hash64() byte-for-byte.
uint64_t computeMipHash64(int width, int height, const void* data, int imageSize) {
    uint64_t h = 14695981039346656037ULL;
    auto mixByte = [&](uint8_t b) {
        h ^= static_cast<uint64_t>(b);
        h *= 1099511628211ULL;
    };
    const uint32_t uw = static_cast<uint32_t>(width);
    const uint32_t uh = static_cast<uint32_t>(height);
    for (int i = 0; i < 4; ++i) mixByte(static_cast<uint8_t>((uw >> (i * 8)) & 0xFFu));
    for (int i = 0; i < 4; ++i) mixByte(static_cast<uint8_t>((uh >> (i * 8)) & 0xFFu));
    const int n = std::min(512, std::max(0, imageSize));
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (int i = 0; i < n; ++i) {
        mixByte(bytes[i]);
    }
    return h;
}

bool extractJsonStr(const char* json, const char* key, char* out, size_t outSz) {
    if (!json || !key || !out || outSz == 0) return false;
    out[0] = '\0';
    char pat[64];
    std::snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = std::strstr(json, pat);
    if (!p) return false;
    p += std::strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != ':') return false;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != '"') return false;
    ++p;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < outSz) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0;
}

bool extractJsonInt(const char* json, const char* key, int* outVal) {
    if (!json || !key || !outVal) return false;
    char pat[64];
    std::snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = std::strstr(json, pat);
    if (!p) return false;
    p += std::strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != ':') return false;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p == '\0' || ((*p < '0' || *p > '9') && *p != '-')) return false;
    *outVal = static_cast<int>(std::strtol(p, nullptr, 10));
    return true;
}

int extractJsonFloatArrayDash(const char* json, const char* key, float* out, int maxN) {
    if (!json || !key || !out || maxN <= 0) return 0;
    char pat[64];
    std::snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = std::strstr(json, pat);
    if (!p) return 0;
    p = std::strchr(p, '[');
    if (!p) return 0;
    ++p;
    int n = 0;
    while (*p && *p != ']' && n < maxN) {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\r' || *p == '\n') ++p;
        if (*p == ']' || *p == '\0') break;
        char* endPtr = nullptr;
        const float v = std::strtof(p, &endPtr);
        if (endPtr == p) break;
        out[n++] = v;
        p = endPtr;
    }
    return n;
}

bool extractJsonFloat(const char* json, const char* key, float* outVal) {
    if (!json || !key || !outVal) return false;
    char pat[64];
    std::snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = std::strstr(json, pat);
    if (!p) return false;
    p += std::strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != ':') return false;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    char* endPtr = nullptr;
    const float v = std::strtof(p, &endPtr);
    if (endPtr == p) return false;
    *outVal = v;
    return true;
}

bool extractJsonRect4(const char* json, const char* key, int out[4]) {
    if (!json || !key) return false;
    char pat[64];
    std::snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = std::strstr(json, pat);
    if (!p) return false;
    p = std::strchr(p, '[');
    if (!p) return false;
    ++p;
    for (int i = 0; i < 4; ++i) {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\r' || *p == '\n') ++p;
        char* endPtr = nullptr;
        out[i] = static_cast<int>(std::strtol(p, &endPtr, 10));
        if (endPtr == p) return false;
        p = endPtr;
    }
    return true;
}

uint64_t parseHex64(const char* s) {
    if (!s || !s[0]) return 0;
    return static_cast<uint64_t>(std::strtoull(s, nullptr, 16));
}

void ensureActiveCarConfigLocked() {
    const InstalledModInfo* car = modManagerActiveCar();
    const char* curId = (car != nullptr) ? car->id : "";
    if (std::strcmp(g_lastLoadedCarId, curId) == 0) {
        return;
    }
    std::snprintf(g_lastLoadedCarId, sizeof(g_lastLoadedCarId), "%s", curId);
    g_cfg = DashHudConfig{};
    g_latched = LatchedDashTex{};
    if (car == nullptr || car->rootPath[0] == '\0') {
        return;
    }

    char path[320]{};
    if (!modManagerResolveCarAuxFile(car, "dash_hud.json", path, sizeof(path))) {
        std::snprintf(path, sizeof(path), "%s/dash_hud.json", car->rootPath);
    }
    FILE* fp = std::fopen(path, "rb");
    if (!fp) {
        return;
    }
    char buf[2048];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    buf[n] = '\0';

    DashHudConfig c{};
    std::snprintf(c.carId, sizeof(c.carId), "%s", car->id);
    int rect[4]{0, 0, 512, 256};
    if (!extractJsonRect4(buf, "rect", rect)) return;
    c.rectX = rect[0];
    c.rectY = rect[1];
    c.rectW = rect[2];
    c.rectH = rect[3];
    if (c.rectW < 64 || c.rectH < 32 || c.rectW > kMaxDashW || c.rectH > kMaxDashH ||
        (c.rectX & 3) != 0 || (c.rectY & 3) != 0 || (c.rectW & 3) != 0 || (c.rectH & 3) != 0) {
        return;
    }

    extractJsonInt(buf, "atlas_w", &c.atlasW);
    extractJsonInt(buf, "atlas_h", &c.atlasH);
    int orientInt = 0;
    extractJsonInt(buf, "orient", &orientInt);
    c.orient = static_cast<uint8_t>(orientInt & 7);
    extractJsonInt(buf, "max_rpm", &c.maxRpm);
    extractJsonFloat(buf, "top_speed_kmh", &c.topSpeedKmh);
    extractJsonInt(buf, "gears", &c.gears);
    int evInt = 0;
    if (extractJsonInt(buf, "is_ev", &evInt)) {
        c.isEv = (evInt != 0);
    }
    c.gearFracCount = extractJsonFloatArrayDash(buf, "gear_fracs", c.gearFracs, 9);
    // Prefer authoritative mod.json transmission spec when available (keeps 1-speed EV,
    // 2-speed Taycan, and real multi-gear ICE 100% in lockstep with live RR3 Gearbox!).
    if (car->gears >= 1 && car->gears <= 9) {
        c.gears = car->gears;
        c.isEv = car->isEv;
        if (car->gearFracCount > 0) {
            c.gearFracCount = std::min(9, car->gearFracCount);
            for (int i = 0; i < c.gearFracCount; ++i) {
                c.gearFracs[i] = car->gearFracs[i];
            }
        }
    }

    char styleStr[32]{};
    if (extractJsonStr(buf, "style", styleStr, sizeof(styleStr))) {
        if (std::strcmp(styleStr, "f1") == 0) c.style = DashStyle::F1;
        else if (std::strcmp(styleStr, "street") == 0) c.style = DashStyle::Street;
        else if (std::strcmp(styleStr, "wide") == 0) c.style = DashStyle::Wide;
        else c.style = DashStyle::Race;
    }

    char h0[32]{}, h1[32]{};
    extractJsonStr(buf, "tex_hash_m0", h0, sizeof(h0));
    extractJsonStr(buf, "tex_hash_m1", h1, sizeof(h1));
    c.hashM0 = parseHex64(h0);
    c.hashM1 = parseHex64(h1);
    if (c.hashM0 == 0 && c.hashM1 == 0) {
        return;
    }

    if (c.maxRpm < 3000) c.maxRpm = (car->maxRpm >= 3000) ? car->maxRpm : 8000;
    if (c.topSpeedKmh < 120.0f) c.topSpeedKmh = (car->topSpeedKmh > 120.0f) ? car->topSpeedKmh : 290.0f;
    if (c.gears < 1 || c.gears > 9) c.gears = 6;
    c.valid = true;
    g_cfg = c;
}

// ============================================================================
// Crisp Pixel-Aligned Software Telemetry Rasterizer (DXT1-friendly high contrast)
// ============================================================================

inline void setPx(uint8_t* img, int w, int h, int x, int y,
                  uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    uint8_t* p = img + (y * w + x) * 4;
    p[0] = r;
    p[1] = g;
    p[2] = b;
    p[3] = 255;
}

void fillRect(uint8_t* img, int w, int h, int x0, int y0, int rw, int rh,
              uint8_t r, uint8_t g, uint8_t b) {
    const int ax = std::max(0, x0);
    const int ay = std::max(0, y0);
    const int bx = std::min(w, x0 + rw);
    const int by = std::min(h, y0 + rh);
    for (int y = ay; y < by; ++y) {
        uint8_t* row = img + (y * w + ax) * 4;
        for (int x = ax; x < bx; ++x) {
            row[0] = r;
            row[1] = g;
            row[2] = b;
            row[3] = 255;
            row += 4;
        }
    }
}

void strokeRect(uint8_t* img, int w, int h, int x0, int y0, int rw, int rh,
                int thick, uint8_t r, uint8_t g, uint8_t b) {
    fillRect(img, w, h, x0, y0, rw, thick, r, g, b);
    fillRect(img, w, h, x0, y0 + rh - thick, rw, thick, r, g, b);
    fillRect(img, w, h, x0, y0, thick, rh, r, g, b);
    fillRect(img, w, h, x0 + rw - thick, y0, thick, rh, r, g, b);
}

void fillCircle(uint8_t* img, int w, int h, int cx, int cy, int rad,
                uint8_t r, uint8_t g, uint8_t b) {
    const int r2 = rad * rad;
    for (int dy = -rad; dy <= rad; ++dy) {
        for (int dx = -rad; dx <= rad; ++dx) {
            if (dx * dx + dy * dy <= r2) {
                setPx(img, w, h, cx + dx, cy + dy, r, g, b);
            }
        }
    }
}

// Compact crisp 5x7 uppercase/numeric bitmap font for labels & secondary telemetry.
struct Glyph5x7 {
    char ch;
    uint8_t rows[7];
};

constexpr Glyph5x7 kFont5x7[] = {
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
    {':', {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
    {'%', {0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13}},
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
};

const uint8_t* findGlyph5x7(char c) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    for (const auto& g : kFont5x7) {
        if (g.ch == c) return g.rows;
    }
    return nullptr;
}

void drawText5x7(uint8_t* img, int w, int h, int x, int y, int scale,
                 const char* text, uint8_t r, uint8_t g, uint8_t b) {
    if (!text) return;
    int cx = x;
    while (*text) {
        const uint8_t* rows = findGlyph5x7(*text++);
        if (rows) {
            for (int ry = 0; ry < 7; ++ry) {
                const uint8_t bits = rows[ry];
                for (int rx = 0; rx < 5; ++rx) {
                    if (bits & (1u << (4 - rx))) {
                        fillRect(img, w, h, cx + rx * scale, y + ry * scale,
                                 scale, scale, r, g, b);
                    }
                }
            }
        }
        cx += 6 * scale;
    }
}

int measureText5x7(const char* text, int scale) {
    if (!text || !text[0]) return 0;
    return static_cast<int>(std::strlen(text)) * 6 * scale - scale;
}

// Bold razor-sharp 7-segment racing numeral renderer for GIANT Speed & Gear!
// Segments: bit0=top(A), bit1=topR(B), bit2=botR(C), bit3=bot(D),
//           bit4=botL(E), bit5=topL(F), bit6=mid(G).
uint8_t sevenSegMask(char c) {
    switch (c) {
        case '0': return 0x3F;
        case '1': return 0x06;
        case '2': return 0x5B;
        case '3': return 0x4F;
        case '4': return 0x66;
        case '5': return 0x6D;
        case '6': return 0x7D;
        case '7': return 0x07;
        case '8': return 0x7F;
        case '9': return 0x6F;
        case 'N': return 0x37;  // arch N
        case 'D': return 0x5E;  // d/D
        case 'R': return 0x50;  // r
        default:  return 0x00;
    }
}

void drawSevenSegChar(uint8_t* img, int w, int h, int x, int y, int dw, int dh,
                      int thick, char ch, uint8_t r, uint8_t g, uint8_t b) {
    if (ch == 'N' || ch == 'D') {
        // Draw clean crisp block letter N / D at full digit height!
        if (ch == 'N') {
            fillRect(img, w, h, x, y, thick, dh, r, g, b);
            fillRect(img, w, h, x + dw - thick, y, thick, dh, r, g, b);
            for (int row = 0; row < dh; ++row) {
                const int dx = (row * (dw - thick)) / std::max(1, dh - 1);
                fillRect(img, w, h, x + dx, y + row, thick, 1, r, g, b);
            }
        } else {
            fillRect(img, w, h, x, y, thick, dh, r, g, b);
            fillRect(img, w, h, x, y, dw - thick / 2, thick, r, g, b);
            fillRect(img, w, h, x, y + dh - thick, dw - thick / 2, thick, r, g, b);
            fillRect(img, w, h, x + dw - thick, y + thick / 2, thick, dh - thick, r, g, b);
        }
        return;
    }
    const uint8_t mask = sevenSegMask(ch);
    const int halfH = dh / 2;
    const int pad = std::max(1, thick / 4);
    // A (top)
    if (mask & 0x01) fillRect(img, w, h, x + pad, y, dw - 2 * pad, thick, r, g, b);
    // B (top-right)
    if (mask & 0x02) fillRect(img, w, h, x + dw - thick, y + pad, thick, halfH - pad, r, g, b);
    // C (bot-right)
    if (mask & 0x04) fillRect(img, w, h, x + dw - thick, y + halfH, thick, dh - halfH - pad, r, g, b);
    // D (bottom)
    if (mask & 0x08) fillRect(img, w, h, x + pad, y + dh - thick, dw - 2 * pad, thick, r, g, b);
    // E (bot-left)
    if (mask & 0x10) fillRect(img, w, h, x, y + halfH, thick, dh - halfH - pad, r, g, b);
    // F (top-left)
    if (mask & 0x20) fillRect(img, w, h, x, y + pad, thick, halfH - pad, r, g, b);
    // G (middle)
    if (mask & 0x40) fillRect(img, w, h, x + pad, y + halfH - thick / 2, dw - 2 * pad, thick, r, g, b);
}

void drawSevenSegNumber(uint8_t* img, int w, int h, int rightX, int y,
                        int digitW, int digitH, int thick, int gap,
                        const char* str, uint8_t r, uint8_t g, uint8_t b) {
    const int len = static_cast<int>(std::strlen(str));
    int x = rightX - len * digitW - std::max(0, len - 1) * gap;
    for (int i = 0; i < len; ++i) {
        drawSevenSegChar(img, w, h, x, y, digitW, digitH, thick, str[i], r, g, b);
        x += digitW + gap;
    }
}

// Synthesize smooth authentic gear & engine/motor RPM from live vehicle speed + RR3 Gearbox state.
void computeEngineState(const DashHudConfig& cfg, float speedKph, float dtSec,
                        const TimeTrialLiveState& tt,
                        int* outGear, int* outRpm, float* outRpmFrac) {
    const float topSpd = std::max(140.0f, cfg.topSpeedKmh);
    const int maxRpm = std::max(4000, cfg.maxRpm);

    // 1. Single-speed direct-drive EV (Xiaomi YU7 GT / SU7 Ultra / Tesla Plaid / BYD / NIO / MG Cyberster)
    //    or 1-speed kart: NEVER shifts 1-2-3-4-5-6-7-8! Locks 'D' (or '1' for petrol kart) to top speed.
    if (cfg.gears <= 1) {
        if (speedKph < 1.5f) {
            // Direct-drive EV motor is mechanically coupled to wheels: 0 km/h == 0 RPM
            // (never leak donor ICE launch-revving at 23,486 RPM while parked on grid!).
            g_smoothRpm = cfg.isEv ? (g_smoothRpm * 0.45f) : (g_smoothRpm * 0.65f);
            if (g_smoothRpm < 10.0f) g_smoothRpm = 0.0f;
            *outGear = tt.liveReversing ? -1 : 0;  // -1='R', 0='N'
            *outRpm = static_cast<int>(g_smoothRpm + 0.5f);
            *outRpmFrac = std::clamp(g_smoothRpm / static_cast<float>(maxRpm), 0.0f, 1.0f);
            return;
        }
        const float spdFrac = std::clamp(speedKph / topSpd, 0.0f, 1.0f);
        // For EVs, drive motor RPM purely from wheel speed (never donor ICE clutch slip).
        const float targetFrac =
            (!cfg.isEv && tt.hasLiveGearbox && tt.liveNumGears == 1)
                ? std::max(spdFrac, tt.liveRpmFrac * 0.96f)
                : spdFrac;
        g_smoothRpm = g_smoothRpm * 0.65f + (targetFrac * static_cast<float>(maxRpm)) * 0.35f;
        *outGear = tt.liveReversing ? -1 : (cfg.isEv ? 10 : 1);  // -1='R', 10='D', 1='1'
        *outRpm = static_cast<int>(g_smoothRpm + 0.5f);
        *outRpmFrac = std::clamp(g_smoothRpm / static_cast<float>(maxRpm), 0.0f, 1.0f);
        return;
    }

    // 2. Two-speed EV transmission (Porsche Taycan Turbo GT / Audi RS e-tron GT):
    //    Cleanly shifts ONCE from Gear 1 -> Gear 2 at the real AC G2/G1 ratio, NEVER shifts 3..8!
    if (cfg.gears == 2) {
        if (speedKph < 1.5f) {
            g_curGear = 1;
            g_smoothRpm *= 0.65f;
            *outGear = 0;  // 'N'
            *outRpm = static_cast<int>(g_smoothRpm + 0.5f);
            *outRpmFrac = std::clamp(g_smoothRpm / static_cast<float>(maxRpm), 0.0f, 1.0f);
            return;
        }
        const float f1 = (cfg.gearFracCount >= 2 && cfg.gearFracs[0] >= 0.25f && cfg.gearFracs[0] <= 0.72f)
                             ? cfg.gearFracs[0]
                             : 0.48f;
        const float g1Top = topSpd * f1;
        int gear = std::clamp(g_curGear, 1, 2);
        if (tt.hasLiveGearbox && tt.liveNumGears == 2 && tt.liveGear >= 0) {
            gear = std::clamp(tt.liveGear + 1, 1, 2);
        } else {
            if (gear == 1 && speedKph > g1Top * 0.94f) gear = 2;
            else if (gear == 2 && speedKph < g1Top * 0.72f) gear = 1;
        }
        g_curGear = gear;
        const float gTop = (gear == 1) ? std::max(40.0f, g1Top) : topSpd;
        const float rawFrac = std::clamp(speedKph / gTop, 0.0f, 0.995f);
        const float blend = std::clamp(dtSec * 14.0f, 0.25f, 0.85f);
        g_smoothRpm = g_smoothRpm * (1.0f - blend) + (rawFrac * static_cast<float>(maxRpm)) * blend;
        *outGear = gear;  // 1 or 2 ONLY!
        *outRpm = static_cast<int>(g_smoothRpm + 0.5f);
        *outRpmFrac = std::clamp(g_smoothRpm / static_cast<float>(maxRpm), 0.0f, 1.0f);
        return;
    }

    // 3. Multi-gear ICE / Hybrid (3..9 speeds): authentic AC ratios & smooth shift hysteresis
    const int nGears = std::clamp(cfg.gears, 3, 9);
    float gearTop[10]{};
    const float r1 = (cfg.style == DashStyle::F1) ? 0.34f : 0.28f;
    for (int g = 1; g <= nGears; ++g) {
        if (cfg.gearFracCount == nGears && cfg.gearFracs[g - 1] > 0.08f && cfg.gearFracs[g - 1] <= 1.05f) {
            gearTop[g] = topSpd * cfg.gearFracs[g - 1] * 1.02f;
        } else {
            const float t = static_cast<float>(g - 1) / static_cast<float>(std::max(1, nGears - 1));
            gearTop[g] = topSpd * (r1 + (1.03f - r1) * std::pow(t, 1.28f));
        }
    }

    const float idleFrac = (cfg.style == DashStyle::F1) ? 0.24f : 0.14f;
    if (speedKph < 2.0f) {
        g_curGear = 1;
        const float targetRpm = static_cast<float>(maxRpm) * idleFrac;
        g_smoothRpm = g_smoothRpm * 0.7f + targetRpm * 0.3f;
        *outGear = 0;  // Neutral when stopped
        *outRpm = static_cast<int>(g_smoothRpm + 0.5f);
        *outRpmFrac = std::clamp(g_smoothRpm / static_cast<float>(maxRpm), 0.0f, 1.0f);
        return;
    }

    int gear = std::clamp(g_curGear, 1, nGears);
    if (tt.liveReversing) {
        *outGear = -1;
        const float revFrac = std::clamp(speedKph / 55.0f, idleFrac, 0.92f);
        g_smoothRpm = g_smoothRpm * 0.7f + (revFrac * static_cast<float>(maxRpm)) * 0.3f;
        *outRpm = static_cast<int>(g_smoothRpm + 0.5f);
        *outRpmFrac = std::clamp(g_smoothRpm / static_cast<float>(maxRpm), 0.0f, 1.0f);
        return;
    }
    if (tt.hasLiveGearbox && tt.liveGear >= 0 &&
        (tt.liveNumGears == nGears || tt.liveShiftMode == 2)) {
        // Always mirror live RR3 Gearbox when gear counts match OR when player is in
        // Manual Paddle Shift mode (even if donor Gearbox has fewer slots than AC spec).
        const int liveCap = std::clamp(tt.liveNumGears, 1, nGears);
        gear = std::clamp(tt.liveGear + 1, 1, liveCap);
    } else {
        // Hysteresis gear selection for crisp upshifts (~93% RPM) and smooth downshifts (~72% RPM)
        while (gear < nGears && speedKph > gearTop[gear] * 0.93f) {
            ++gear;
        }
        while (gear > 1 && speedKph < gearTop[gear - 1] * 0.72f) {
            --gear;
        }
    }
    g_curGear = gear;

    // Map speed within current gear to realistic RPM (with slight clutch slip off the line in 1st)
    float rawFrac = (tt.hasLiveGearbox && tt.liveShiftMode == 2 && tt.liveRpmFrac > 0.05f)
                        ? tt.liveRpmFrac
                        : (speedKph / std::max(20.0f, gearTop[gear]));
    if (gear == 1) {
        rawFrac = std::max(idleFrac + 0.08f, rawFrac);
    } else {
        rawFrac = std::max(idleFrac, rawFrac);
    }
    rawFrac = std::clamp(rawFrac, idleFrac, 0.995f);
    const float targetRpm = rawFrac * static_cast<float>(maxRpm);
    const float blend = std::clamp(dtSec * 14.0f, 0.25f, 0.85f);
    g_smoothRpm = g_smoothRpm * (1.0f - blend) + targetRpm * blend;

    *outGear = gear;
    *outRpm = static_cast<int>(g_smoothRpm + 0.5f);
    *outRpmFrac = std::clamp(g_smoothRpm / static_cast<float>(maxRpm), 0.0f, 1.0f);
}

void formatLapShort(double sec, char* out, size_t outSz) {
    if (sec <= 0.001) {
        std::snprintf(out, outSz, "0:00.0");
        return;
    }
    const int mins = static_cast<int>(sec) / 60;
    const double rem = sec - mins * 60.0;
    std::snprintf(out, outSz, "%d:%04.1f", mins, rem);
}

// Render complete high-contrast 512x256 (or scaled cw x ch) OLED dashboard!
void renderDashCanvas(uint8_t* img, int cw, int ch, const DashHudConfig& cfg,
                      float speedKph, int gear, int rpm, float rpmFrac,
                      float accelKphPerSec, const TimeTrialLiveState& tt) {
    const float sx = static_cast<float>(cw) / 512.0f;
    const float sy = static_cast<float>(ch) / 256.0f;
    auto X = [&](int v) { return static_cast<int>(v * sx + 0.5f); };
    auto Y = [&](int v) { return static_cast<int>(v * sy + 0.5f); };
    const int sc2 = std::max(1, static_cast<int>(2.0f * std::min(sx, sy) + 0.35f));
    const int sc3 = std::max(1, static_cast<int>(3.0f * std::min(sx, sy) + 0.35f));

    // Deep OLED carbon-slate background + crisp subtle outer bezel frame.
    // Round-wheel digital clusters (Street / Wide: Bentley, Purosangue, AMG, SU7, Brabus)
    // view the screen through the D-shaped steering-wheel arch, so center ALL active
    // telemetry cleanly in X=76..436, Y=56..220 (below the top rim, inside left/right
    // rims, and above the bottom airbag hub!). Open-top Race/F1 wheel screens keep
    // their full-height X=46..466, Y=12..200 layout.
    const bool roundWheelArch =
        (cfg.style == DashStyle::Street || cfg.style == DashStyle::Wide);
    const uint8_t bgR = (cfg.style == DashStyle::Street) ? 8 : 10;
    const uint8_t bgG = (cfg.style == DashStyle::Street) ? 12 : 12;
    const uint8_t bgB = (cfg.style == DashStyle::Street) ? 20 : 16;
    fillRect(img, cw, ch, 0, 0, cw, ch, bgR, bgG, bgB);
    if (roundWheelArch) {
        strokeRect(img, cw, ch, X(72), Y(50), cw - X(144), Y(174),
                   std::max(1, X(2)), 42, 50, 64);
    } else {
        strokeRect(img, cw, ch, X(8), Y(4), cw - X(16), Y(198),
                   std::max(1, X(2)), 42, 50, 64);
    }

    // 1. TOP SHIFT-LED BAR (ICE: 15 shift LEDs; 1-speed EV: smooth cyan/electric power LEDs, NO shift flash!)
    const bool allowShiftFlash = !(cfg.isEv && cfg.gears <= 1);
    const bool shiftFlash = allowShiftFlash && (rpmFrac >= 0.94f) && ((g_animPhase & 2u) == 0u);
    const int nLeds = 15;
    const int ledRad = roundWheelArch ? std::max(3, Y(5)) : std::max(3, Y(7));
    const int ledY = roundWheelArch ? Y(62) : Y(16);
    for (int i = 0; i < nLeds; ++i) {
        const int lx = roundWheelArch ? X(124 + i * 19) : X(58 + i * 28);
        const float thresh = (cfg.isEv && cfg.gears <= 1)
                                 ? (0.08f + (static_cast<float>(i) / static_cast<float>(nLeds - 1)) * 0.88f)
                                 : (0.58f + (static_cast<float>(i) / static_cast<float>(nLeds - 1)) * 0.37f);
        const bool lit = (rpmFrac >= thresh) || shiftFlash;
        uint8_t lr = 26, lg = 30, lb = 36;
        if (lit) {
            if (cfg.isEv) {
                if (i < 9) {
                    lr = 28; lg = 220; lb = 255;  // Electric cyan
                } else if (i < 13) {
                    lr = 84; lg = 148; lb = 255;  // Electric blue
                } else {
                    lr = 190; lg = 96; lb = 255;  // Peak EV boost violet
                }
            } else if (shiftFlash) {
                lr = 60; lg = 225; lb = 255;  // Electric shift-point flash!
            } else if (i < 5) {
                lr = 32; lg = 235; lb = 92;   // Green
            } else if (i < 10) {
                lr = 255; lg = 200; lb = 24;  // Amber/Yellow
            } else {
                lr = 255; lg = 44; lb = 44;   // Redline Crimson
            }
        }
        fillCircle(img, cw, ch, lx, ledY, ledRad, lr, lg, lb);
    }

    // 2. SEGMENTED RPM / EV POWER BAR (28 crisp blocks across upper safe band)
    const int barY = roundWheelArch ? Y(75) : Y(31);
    const int barH = roundWheelArch ? std::max(6, Y(16)) : std::max(7, Y(19));
    const int nSegs = roundWheelArch ? 24 : 28;
    const int barLeft = roundWheelArch ? X(108) : X(46);
    const int barW = roundWheelArch ? (cw - X(216)) : (cw - X(92));
    fillRect(img, cw, ch, barLeft - 2, barY - 2, barW + 4, barH + 4, 18, 22, 30);
    for (int s = 0; s < nSegs; ++s) {
        const float sf = static_cast<float>(s + 1) / static_cast<float>(nSegs);
        const int sx0 = barLeft + (s * barW) / nSegs;
        const int sw = std::max(2, (barW / nSegs) - std::max(2, X(3)));
        uint8_t sr = 28, sg = 34, sb = 44;
        if (rpmFrac >= sf - 0.02f) {
            if (cfg.isEv) {
                if (sf < 0.68f) {
                    sr = 24; sg = 220; sb = 255;  // Sleek EV cyan
                } else if (sf < 0.88f) {
                    sr = 72; sg = 145; sb = 255;  // High-output EV blue
                } else {
                    sr = 185; sg = 88; sb = 255;  // Peak EV discharge violet
                }
            } else if (sf < 0.65f) {
                if (cfg.style == DashStyle::Street) {
                    sr = 24; sg = 215; sb = 255;  // Sleek cyan
                } else {
                    sr = 36; sg = 232; sb = 96;   // Motorsport green
                }
            } else if (sf < 0.85f) {
                sr = 255; sg = 196; sb = 24;      // Gold/amber
            } else {
                sr = 255; sg = 42; sb = 42;       // Redline
            }
        }
        fillRect(img, cw, ch, sx0, barY, sw, barH, sr, sg, sb);
    }

    // Subtle divider below RPM bar
    if (roundWheelArch) {
        fillRect(img, cw, ch, X(84), Y(97), cw - X(168), std::max(1, Y(2)), 44, 54, 70);
    } else {
        fillRect(img, cw, ch, X(44), Y(56), cw - X(88), std::max(1, Y(2)), 44, 54, 70);
    }

    // 3. MAIN CENTER STAGE: GIANT GEAR + GIANT SPEED (KM/H or MPH) + LIVE RPM + THR/BRK
    char gearCh = 'N';
    if (gear < 0) gearCh = 'R';
    else if (gear == 10) gearCh = 'D';
    else if (gear >= 1 && gear <= 9) gearCh = static_cast<char>('0' + gear);

    const bool useKmh = tt.useKilometerUnits;
    const char* unitStr = useKmh ? "KM/H" : "MPH";
    // Clamp tiny parked physics jitter (< 1.5 km/h) cleanly to 0 so stationary cars never read "1".
    const float cleanKph = (speedKph < 1.5f) ? 0.0f : speedKph;
    const float displaySpd = useKmh ? cleanKph : (cleanKph * 0.621371f);
    char spdStr[16];
    const int spdInt = std::clamp(static_cast<int>(displaySpd + 0.5f), 0, 599);
    std::snprintf(spdStr, sizeof(spdStr), "%d", spdInt);

    char rpmStr[24];
    std::snprintf(rpmStr, sizeof(rpmStr), "%d", rpm);

    if (cfg.style == DashStyle::Wide) {
        // ULTRA-WIDE DUAL-PANEL CLUSTER (Ferrari Purosangue / Porsche 992):
        // Centered vertically in Y=104..188 with crisp X=88..424 arch margin
        // (synced with ac_to_rr3_car.py aperture UV-fitting: zero double-shrink,
        // zero rim clipping, clear center channel for 992 tach pods!).
        const int lx0 = X(88), ly0 = Y(104), lw = X(136), lh = Y(84);
        fillRect(img, cw, ch, lx0, ly0, lw, lh, 14, 20, 32);
        strokeRect(img, cw, ch, lx0, ly0, lw, lh, std::max(2, X(2)), 48, 120, 185);
        const bool redGear = (rpmFrac >= 0.91f);
        fillRect(img, cw, ch, lx0 + X(5), ly0 + Y(7), X(30), Y(42),
                 redGear ? 75 : 22, redGear ? 18 : 28, redGear ? 18 : 42);
        strokeRect(img, cw, ch, lx0 + X(5), ly0 + Y(7), X(30), Y(42), std::max(2, X(2)),
                   255, redGear ? 52 : 210, redGear ? 52 : 40);
        drawSevenSegChar(img, cw, ch, lx0 + X(10), ly0 + Y(12), X(20), Y(32),
                         std::max(3, X(4)), gearCh, 255, 235, 64);
        drawText5x7(img, cw, ch, lx0 + X(6), ly0 + Y(56), sc2, unitStr, 95, 215, 255);
        drawSevenSegNumber(img, cw, ch, lx0 + X(130), ly0 + Y(14), X(24), Y(46),
                           std::max(3, X(5)), X(4), spdStr, 255, 255, 255);

        // Right panel: RPM + THR/BRK bars
        const int rx0 = X(288), ry0 = Y(104), rw = X(136), rh = Y(84);
        fillRect(img, cw, ch, rx0, ry0, rw, rh, 14, 20, 32);
        strokeRect(img, cw, ch, rx0, ry0, rw, rh, std::max(2, X(2)), 48, 120, 185);
        drawText5x7(img, cw, ch, rx0 + X(8), ry0 + Y(7), sc2, "RPM", 160, 185, 210);
        drawText5x7(img, cw, ch, rx0 + X(52), ry0 + Y(7), sc2, rpmStr, 64, 240, 130);
        const float thrF = std::clamp((accelKphPerSec + 2.0f) / 38.0f, 0.0f, 1.0f);
        const float brkF = std::clamp((-accelKphPerSec - 2.0f) / 50.0f, 0.0f, 1.0f);
        drawText5x7(img, cw, ch, rx0 + X(8), ry0 + Y(34), sc2, "THR", 64, 230, 110);
        fillRect(img, cw, ch, rx0 + X(48), ry0 + Y(36), X(78), Y(11), 24, 30, 38);
        fillRect(img, cw, ch, rx0 + X(48), ry0 + Y(36),
                 static_cast<int>(X(78) * thrF), Y(11), 38, 236, 98);
        drawText5x7(img, cw, ch, rx0 + X(8), ry0 + Y(58), sc2, "BRK", 255, 86, 86);
        fillRect(img, cw, ch, rx0 + X(48), ry0 + Y(60), X(78), Y(11), 24, 30, 38);
        fillRect(img, cw, ch, rx0 + X(48), ry0 + Y(60),
                 static_cast<int>(X(78) * brkF), Y(11), 255, 48, 48);
    } else if (cfg.style == DashStyle::Street) {
        // STREET / DIGITAL CLUSTER (Bentley / SU7 / AMG / Brabus):
        // Centered inside round SW arch (X=82..430, Y=104..188) — zero top/side rim graze!
        const int gx0 = X(82), gy0 = Y(104), gw = X(78), gh = Y(84);
        fillRect(img, cw, ch, gx0, gy0, gw, gh, 16, 24, 38);
        strokeRect(img, cw, ch, gx0, gy0, gw, gh, std::max(2, X(3)),
                   rpmFrac > 0.90f ? 255 : 40, rpmFrac > 0.90f ? 50 : 210,
                   rpmFrac > 0.90f ? 50 : 255);
        drawText5x7(img, cw, ch, gx0 + X(10), gy0 + Y(6), sc2, "GEAR", 130, 170, 210);
        drawSevenSegChar(img, cw, ch, gx0 + X(20), gy0 + Y(25), X(38), Y(52),
                         std::max(3, X(8)), gearCh, 255, 224, 64);

        // Center GIANT SPEED
        drawSevenSegNumber(img, cw, ch, X(312), Y(106), X(40), Y(62),
                           std::max(3, X(9)), X(7), spdStr, 255, 255, 255);
        drawText5x7(img, cw, ch, X(222), Y(174), sc2, unitStr, 80, 215, 255);

        // Right RPM & Pedal box
        const int rx0 = X(326), ry0 = Y(104), rw = X(104), rh = Y(84);
        fillRect(img, cw, ch, rx0, ry0, rw, rh, 16, 22, 34);
        strokeRect(img, cw, ch, rx0, ry0, rw, rh, std::max(1, X(2)), 48, 62, 84);
        drawText5x7(img, cw, ch, rx0 + X(8), ry0 + Y(7), sc2, "RPM", 150, 170, 195);
        drawText5x7(img, cw, ch, rx0 + X(8), ry0 + Y(24), sc2, rpmStr, 255, 235, 110);

        // Live THR / BRK bars
        const float thrF = std::clamp((accelKphPerSec + 2.0f) / 36.0f, 0.0f, 1.0f);
        const float brkF = std::clamp((-accelKphPerSec - 2.0f) / 48.0f, 0.0f, 1.0f);
        drawText5x7(img, cw, ch, rx0 + X(8), ry0 + Y(46), sc2, "THR", 64, 230, 110);
        fillRect(img, cw, ch, rx0 + X(46), ry0 + Y(48), X(50), Y(10), 26, 34, 42);
        fillRect(img, cw, ch, rx0 + X(46), ry0 + Y(48),
                 static_cast<int>(X(50) * thrF), Y(10), 42, 235, 105);
        drawText5x7(img, cw, ch, rx0 + X(8), ry0 + Y(64), sc2, "BRK", 255, 84, 84);
        fillRect(img, cw, ch, rx0 + X(46), ry0 + Y(66), X(50), Y(10), 26, 34, 42);
        fillRect(img, cw, ch, rx0 + X(46), ry0 + Y(66),
                 static_cast<int>(X(50) * brkF), Y(10), 255, 52, 52);
    } else {
        // MOTORSPORT RACE / F1 TELEMETRY (MoTeC / Bosch / F1 OLED):
        // Safe X=46..466, Y=62..162 window so wheel bezels never clip!
        const int gx0 = X(212), gy0 = Y(62), gw = X(88), gh = Y(100);
        const bool redGear = (rpmFrac >= 0.91f);
        fillRect(img, cw, ch, gx0, gy0, gw, gh, redGear ? 70 : 20, redGear ? 16 : 24, redGear ? 18 : 32);
        strokeRect(img, cw, ch, gx0, gy0, gw, gh, std::max(2, X(4)),
                   255, redGear ? 52 : 208, redGear ? 52 : 36);
        drawSevenSegChar(img, cw, ch, gx0 + X(20), gy0 + Y(14), X(48), Y(72),
                         std::max(4, X(11)), gearCh, 255, 235, 64);

        // Left: GIANT SPEED safely inset from bezel edge (X=48..198)
        drawText5x7(img, cw, ch, X(48), Y(64), sc2, unitStr, 120, 210, 255);
        drawSevenSegNumber(img, cw, ch, X(198), Y(84), X(38), Y(68),
                           std::max(3, X(8)), X(7), spdStr, 255, 255, 255);

        // Right: Live RPM + THR/BRK bars (X=312..464)
        const int rx0 = X(312);
        drawText5x7(img, cw, ch, rx0, Y(64), sc2, "RPM", 180, 192, 210);
        drawText5x7(img, cw, ch, rx0, Y(84), sc3, rpmStr, 64, 240, 130);

        const float thrF = std::clamp((accelKphPerSec + 2.0f) / 38.0f, 0.0f, 1.0f);
        const float brkF = std::clamp((-accelKphPerSec - 2.0f) / 50.0f, 0.0f, 1.0f);
        drawText5x7(img, cw, ch, rx0, Y(120), sc2, "THR", 64, 230, 110);
        fillRect(img, cw, ch, rx0 + X(46), Y(122), X(104), Y(12), 24, 30, 38);
        fillRect(img, cw, ch, rx0 + X(46), Y(122),
                 static_cast<int>(X(104) * thrF), Y(12), 38, 236, 98);
        drawText5x7(img, cw, ch, rx0, Y(142), sc2, "BRK", 255, 86, 86);
        fillRect(img, cw, ch, rx0 + X(46), Y(144), X(104), Y(12), 24, 30, 38);
        fillRect(img, cw, ch, rx0 + X(46), Y(144),
                 static_cast<int>(X(104) * brkF), Y(12), 255, 48, 48);
    }

    // 4. TELEMETRY FOOTER BAR (LAP / TIME / DELTA or TEMP)
    // Round-wheel clusters place footer at Y=201, X=84..428 (centered above airbag hub
    // and well inside curved side rims); Race/F1 keeps Y=179, X=48..464.
    const int fDivY = roundWheelArch ? Y(194) : Y(170);
    const int fTxtY = roundWheelArch ? Y(201) : Y(179);
    const int fPadX = (cfg.style == DashStyle::Wide) ? X(90) : (roundWheelArch ? X(84) : X(48));
    fillRect(img, cw, ch, fPadX - X(2), fDivY, cw - 2 * (fPadX - X(2)), std::max(1, Y(2)), 44, 54, 70);
    char lapTimeStr[24];
    formatLapShort(tt.currentLapSec, lapTimeStr, sizeof(lapTimeStr));
    char leftBuf[48];
    std::snprintf(leftBuf, sizeof(leftBuf), "L%d %s",
                  std::max(1, tt.lapNumber), lapTimeStr);
    drawText5x7(img, cw, ch, fPadX, fTxtY, sc2, leftBuf, 210, 224, 240);

    char rightBuf[48];
    uint8_t dr = 110, dg = 225, db = 165;
    if (tt.hasDelta) {
        std::snprintf(rightBuf, sizeof(rightBuf), "%+.2f", tt.deltaSec);
        if (tt.deltaSec <= 0.0) {
            dr = 48; dg = 240; db = 112;
        } else {
            dr = 255; dg = 78; db = 78;
        }
    } else if (cfg.isEv) {
        std::snprintf(rightBuf, sizeof(rightBuf), "BAT 94 TYR 85");
        dr = 64; dg = 225; db = 255;
    } else {
        std::snprintf(rightBuf, sizeof(rightBuf), "OIL 92 TYR 85");
        dr = 135; dg = 185; db = 225;
    }
    const int rwText = measureText5x7(rightBuf, sc2);
    drawText5x7(img, cw, ch, cw - fPadX - rwText, fTxtY, sc2, rightBuf, dr, dg, db);
}

// Apply 3-bit orientation (bit0=flipX, bit1=flipY, bit2=swapXY) from logical
// canvas (cw x ch) into target texture buffer (tw x th).
void orientCanvas(const uint8_t* src, int cw, int ch,
                  uint8_t* dst, int tw, int th, uint8_t orient) {
    const bool flipX = (orient & 1u) != 0;
    const bool flipY = (orient & 2u) != 0;
    const bool swapXY = (orient & 4u) != 0;
    if (!flipX && !flipY && !swapXY && cw == tw && ch == th) {
        std::memcpy(dst, src, static_cast<size_t>(tw) * th * 4);
        return;
    }
    for (int y = 0; y < th; ++y) {
        for (int x = 0; x < tw; ++x) {
            int sx = swapXY ? ((y * cw) / th) : ((x * cw) / tw);
            int sy = swapXY ? ((x * ch) / tw) : ((y * ch) / th);
            if (flipX) sx = cw - 1 - sx;
            if (flipY) sy = ch - 1 - sy;
            sx = std::clamp(sx, 0, cw - 1);
            sy = std::clamp(sy, 0, ch - 1);
            const uint8_t* sp = src + (sy * cw + sx) * 4;
            uint8_t* dp = dst + (y * tw + x) * 4;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = 255;
        }
    }
}

// ============================================================================
// Ultra-Fast DXT1 Block Encoder (pure C++, zero heap, <0.4ms for 512x256 + mips)
// ============================================================================

inline uint16_t packRgb565(int r, int g, int b) {
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

inline void encodeDxt1Block(const uint8_t* rgba, int strideBytes, uint8_t out[8]) {
    int minR = 255, minG = 255, minB = 255;
    int maxR = 0, maxG = 0, maxB = 0;
    uint8_t px[16][3];

    for (int by = 0; by < 4; ++by) {
        const uint8_t* row = rgba + by * strideBytes;
        for (int bx = 0; bx < 4; ++bx) {
            const int r = row[bx * 4 + 0];
            const int g = row[bx * 4 + 1];
            const int b = row[bx * 4 + 2];
            const int idx = by * 4 + bx;
            px[idx][0] = static_cast<uint8_t>(r);
            px[idx][1] = static_cast<uint8_t>(g);
            px[idx][2] = static_cast<uint8_t>(b);
            if (r < minR) minR = r;
            if (g < minG) minG = g;
            if (b < minB) minB = b;
            if (r > maxR) maxR = r;
            if (g > maxG) maxG = g;
            if (b > maxB) maxB = b;
        }
    }

    // Fast path for flat/uniform 4x4 blocks (~70% of the OLED dashboard is solid background):
    // emit 4-color opaque DXT1 with all-zero index bits in O(1), skipping 64 distance checks!
    if (maxR == minR && maxG == minG && maxB == minB) {
        uint16_t c0 = packRgb565(maxR, maxG, maxB);
        uint16_t c1 = c0;
        if (c0 < 0xFFFFu) ++c0;
        else --c1;
        out[0] = static_cast<uint8_t>(c0 & 0xFFu);
        out[1] = static_cast<uint8_t>((c0 >> 8) & 0xFFu);
        out[2] = static_cast<uint8_t>(c1 & 0xFFu);
        out[3] = static_cast<uint8_t>((c1 >> 8) & 0xFFu);
        out[4] = 0u;
        out[5] = 0u;
        out[6] = 0u;
        out[7] = 0u;
        return;
    }

    // Slight bounding-box inset improves anti-aliased text contrast on DXT1.
    const int inR = (maxR - minR) >> 4;
    const int inG = (maxG - minG) >> 4;
    const int inB = (maxB - minB) >> 4;
    minR = std::min(255, minR + inR);
    minG = std::min(255, minG + inG);
    minB = std::min(255, minB + inB);
    maxR = std::max(0, maxR - inR);
    maxG = std::max(0, maxG - inG);
    maxB = std::max(0, maxB - inB);

    uint16_t c0 = packRgb565(maxR, maxG, maxB);
    uint16_t c1 = packRgb565(minR, minG, minB);
    if (c0 < c1) {
        std::swap(c0, c1);
    } else if (c0 == c1) {
        // Ensure 4-color opaque DXT1 mode (never accidental 1-bit alpha black!).
        if (c0 < 0xFFFFu) ++c0;
        else --c1;
    }

    // Reconstruct the 4 RGB palette entries with exact integer shifts (zero divisions!)
    int pal[4][3];
    const int r0 = (c0 >> 11) & 31;
    const int g0 = (c0 >> 5) & 63;
    const int b0 = c0 & 31;
    const int r1 = (c1 >> 11) & 31;
    const int g1 = (c1 >> 5) & 63;
    const int b1 = c1 & 31;
    pal[0][0] = (r0 << 3) | (r0 >> 2);
    pal[0][1] = (g0 << 2) | (g0 >> 4);
    pal[0][2] = (b0 << 3) | (b0 >> 2);
    pal[1][0] = (r1 << 3) | (r1 >> 2);
    pal[1][1] = (g1 << 2) | (g1 >> 4);
    pal[1][2] = (b1 << 3) | (b1 >> 2);
    for (int k = 0; k < 3; ++k) {
        pal[2][k] = ((2 * pal[0][k] + pal[1][k] + 1) * 21846) >> 16;
        pal[3][k] = ((pal[0][k] + 2 * pal[1][k] + 1) * 21846) >> 16;
    }

    uint32_t bits = 0;
    for (int i = 0; i < 16; ++i) {
        int bestIdx = 0;
        int bestDist = 0x7FFFFFFF;
        const int r = px[i][0], g = px[i][1], b = px[i][2];
        for (int p = 0; p < 4; ++p) {
            const int dr = r - pal[p][0];
            const int dg = g - pal[p][1];
            const int db = b - pal[p][2];
            const int d = dr * dr + dg * dg + db * db;
            if (d < bestDist) {
                bestDist = d;
                bestIdx = p;
            }
        }
        bits |= (static_cast<uint32_t>(bestIdx) << (i * 2));
    }

    out[0] = static_cast<uint8_t>(c0 & 0xFFu);
    out[1] = static_cast<uint8_t>((c0 >> 8) & 0xFFu);
    out[2] = static_cast<uint8_t>(c1 & 0xFFu);
    out[3] = static_cast<uint8_t>((c1 >> 8) & 0xFFu);
    out[4] = static_cast<uint8_t>(bits & 0xFFu);
    out[5] = static_cast<uint8_t>((bits >> 8) & 0xFFu);
    out[6] = static_cast<uint8_t>((bits >> 16) & 0xFFu);
    out[7] = static_cast<uint8_t>((bits >> 24) & 0xFFu);
}

int encodeRgbaToDxt1(const uint8_t* rgba, int w, int h, uint8_t* outDxt) {
    const int bw = w / 4;
    const int bh = h / 4;
    const int stride = w * 4;
    uint8_t* dst = outDxt;
    for (int by = 0; by < bh; ++by) {
        const uint8_t* rowPtr = rgba + (by * 4) * stride;
        for (int bx = 0; bx < bw; ++bx) {
            encodeDxt1Block(rowPtr + bx * 16, stride, dst);
            dst += 8;
        }
    }
    return bw * bh * 8;
}

void downsample2x(const uint8_t* src, int sw, int sh, uint8_t* dst) {
    const int dw = sw / 2;
    const int dh = sh / 2;
    for (int y = 0; y < dh; ++y) {
        const uint8_t* r0 = src + (y * 2) * sw * 4;
        const uint8_t* r1 = r0 + sw * 4;
        uint8_t* out = dst + y * dw * 4;
        for (int x = 0; x < dw; ++x) {
            const uint8_t* p00 = r0 + (x * 2) * 4;
            const uint8_t* p01 = p00 + 4;
            const uint8_t* p10 = r1 + (x * 2) * 4;
            const uint8_t* p11 = p10 + 4;
            out[0] = static_cast<uint8_t>((p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2);
            out[1] = static_cast<uint8_t>((p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2);
            out[2] = static_cast<uint8_t>((p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2);
            out[3] = 255;
            out += 4;
        }
    }
}

}  // namespace

void liveDashHudOnCompressedTexImage2D(GLenum target, GLint level,
                                       GLenum internalformat, GLsizei width,
                                       GLsizei height, GLsizei imageSize,
                                       const void* data, GLuint boundTexId) {
    if (target != GL_TEXTURE_2D || data == nullptr || imageSize < 64) {
        return;
    }
    // Only DXT1 RGB / DXT1 RGBA are used for RR3 _int / _sw textures
    if (internalformat != 0x83F0u && internalformat != 0x83F1u) {
        return;
    }
    if (modManagerActiveCarIndex() < 0) {
        return;
    }

    mutexLock(&g_dashMutex);
    ensureActiveCarConfigLocked();
    if (!g_cfg.valid) {
        mutexUnlock(&g_dashMutex);
        return;
    }

    if (level == 0) {
        if (width >= 256 && height >= 256 && imageSize >= 512) {
            const uint64_t h = computeMipHash64(width, height, data, imageSize);
            if ((g_cfg.hashM0 != 0 && h == g_cfg.hashM0) ||
                (g_cfg.hashM1 != 0 && h == g_cfg.hashM1)) {
                GLuint tid = boundTexId;
                if (tid == 0) {
                    GLint cur2D = 0;
                    ::glGetIntegerv(GL_TEXTURE_BINDING_2D, &cur2D);
                    tid = static_cast<GLuint>(cur2D);
                }
                if (tid != 0) {
                    g_latched.texId = tid;
                    g_latched.internalformat = internalformat;
                    g_latched.uploadedW = width;
                    g_latched.uploadedH = height;
                    g_latched.maxMipLevel = 0;
                    g_latched.loggedFirstUpload = false;
                    char msg[192];
                    std::snprintf(msg, sizeof(msg),
                                  "car=%s tex=%u dim=%dx%d fmt=0x%x rect=[%d,%d,%d,%d] orient=%u",
                                  g_cfg.carId, tid, static_cast<int>(width),
                                  static_cast<int>(height), static_cast<unsigned>(internalformat),
                                  g_cfg.rectX, g_cfg.rectY, g_cfg.rectW, g_cfg.rectH,
                                  static_cast<unsigned>(g_cfg.orient));
                    appendGuestBootLine(kDashLogPath, "live-dash-latched", 0, tid, msg);
                }
            }
        }
    } else if (level > 0 && g_latched.texId != 0) {
        GLuint tid = boundTexId;
        if (tid == 0) {
            GLint cur2D = 0;
            ::glGetIntegerv(GL_TEXTURE_BINDING_2D, &cur2D);
            tid = static_cast<GLuint>(cur2D);
        }
        if (tid == g_latched.texId && level > g_latched.maxMipLevel) {
            g_latched.maxMipLevel = level;
        }
    }
    mutexUnlock(&g_dashMutex);
}

void liveDashHudOnDeleteTextures(GLsizei n, const GLuint* textures) {
    if (n <= 0 || textures == nullptr) return;
    mutexLock(&g_dashMutex);
    if (g_latched.texId != 0) {
        for (GLsizei i = 0; i < n; ++i) {
            if (textures[i] == g_latched.texId) {
                g_latched = LatchedDashTex{};
                break;
            }
        }
    }
    mutexUnlock(&g_dashMutex);
}

void liveDashHudTick() {
    if (modManagerActiveCarIndex() < 0) {
        return;
    }

    const TimeTrialLiveState tt = timeTrialLiveState();
    if (!tt.inRaceScene) {
        g_wasInRace = false;
        g_didInitialRaceUpload = false;
        g_lastUploadSpdInt = -1;
        g_lastUploadGear = -99;
        g_lastUploadRpmBucket = -1;
        g_lastUploadLapTenths = -1;
        g_prevSpeedKph = 0.0f;
        g_smoothAccel = 0.0f;
        g_curGear = 1;
        return;
    }

    mutexLock(&g_dashMutex);
    ensureActiveCarConfigLocked();
    const bool ready = g_cfg.valid && g_latched.texId != 0;
    const DashHudConfig cfg = g_cfg;
    const LatchedDashTex tex = g_latched;
    mutexUnlock(&g_dashMutex);

    if (!ready) {
        return;
    }

    // Outside Cockpit View, only upload once on race entry (for exterior/glass
    // preview) so Chase/Bonnet/Bumper cameras pay ZERO DXT1 encode or texture
    // sub-upload synchronization cost!
    const bool inCockpitCam = (timeTrialActiveRaceCamView() == 1);
    if (!inCockpitCam && g_didInitialRaceUpload) {
        return;
    }

    // Throttle live cockpit OLED updates to ~10 Hz (100ms) so Switch CPU/GPU
    // overhead stays < 0.3% and never creates a Mesa Nouveau BO-wait feedback loop.
    const uint64_t nowTick = armGetSystemTick();
    double dtSec = 0.10;
    if (g_wasInRace && g_lastUpdateTick != 0 && nowTick > g_lastUpdateTick) {
        dtSec = static_cast<double>(armTicksToNs(nowTick - g_lastUpdateTick)) * 1e-9;
        if (dtSec < 0.095) {
            return;
        }
        if (dtSec > 0.5) dtSec = 0.10;
    }
    g_lastUpdateTick = nowTick;
    g_wasInRace = true;
    ++g_animPhase;

    // Verify GL texture is still valid before touching it
    if (!::glIsTexture(tex.texId)) {
        mutexLock(&g_dashMutex);
        if (g_latched.texId == tex.texId) g_latched = LatchedDashTex{};
        mutexUnlock(&g_dashMutex);
        return;
    }

    // Scale rect proportionally if RR3 skipped mip 0 (e.g. uploaded 1024x1024 for a 2048x2048 atlas)
    const int scaleDiv = std::max(1, cfg.atlasW / std::max(1, tex.uploadedW));
    const int rx = (cfg.rectX / scaleDiv) & ~3;
    const int ry = (cfg.rectY / scaleDiv) & ~3;
    const int rw = std::clamp((cfg.rectW / scaleDiv) & ~3, 32, kMaxDashW);
    const int rh = std::clamp((cfg.rectH / scaleDiv) & ~3, 16, kMaxDashH);
    if (rx + rw > tex.uploadedW || ry + rh > tex.uploadedH) {
        return;
    }

    // Compute live acceleration & realistic engine RPM / gear
    const float spd = std::max(0.0f, tt.speedKph);
    const float rawAccel = (spd - g_prevSpeedKph) / static_cast<float>(std::max(0.02, dtSec));
    g_prevSpeedKph = spd;
    g_smoothAccel = g_smoothAccel * 0.60f + std::clamp(rawAccel, -120.0f, 120.0f) * 0.40f;

    int gear = 0;
    int rpm = 0;
    float rpmFrac = 0.0f;
    computeEngineState(cfg, spd, static_cast<float>(dtSec), tt, &gear, &rpm, &rpmFrac);

    // Skip redundant DXT1 re-encode + GPU texture upload if telemetry hasn't visibly changed
    const float cleanKphNow = (spd < 1.5f) ? 0.0f : spd;
    const float dispSpdNow = tt.useKilometerUnits ? cleanKphNow : (cleanKphNow * 0.621371f);
    const int spdIntNow = std::clamp(static_cast<int>(dispSpdNow + 0.5f), 0, 599);
    const int rpmBucketNow = rpm / 220;
    const int lapTenthsNow = static_cast<int>(tt.currentLapSec * 10.0);
    if (g_didInitialRaceUpload &&
        spdIntNow == g_lastUploadSpdInt &&
        gear == g_lastUploadGear &&
        rpmBucketNow == g_lastUploadRpmBucket &&
        lapTenthsNow == g_lastUploadLapTenths &&
        rpmFrac < 0.94f) {
        return;
    }
    g_didInitialRaceUpload = true;
    g_lastUploadSpdInt = spdIntNow;
    g_lastUploadGear = gear;
    g_lastUploadRpmBucket = rpmBucketNow;
    g_lastUploadLapTenths = lapTenthsNow;

    // Render logical landscape OLED telemetry canvas -> apply exact 3D mesh UV orientation
    const bool swapXY = (cfg.orient & 4u) != 0;
    const int logW = swapXY ? rh : rw;
    const int logH = swapXY ? rw : rh;
    renderDashCanvas(g_canvasRgba, logW, logH, cfg, spd, gear, rpm, rpmFrac, g_smoothAccel, tt);
    orientCanvas(g_canvasRgba, logW, logH, g_orientedRgba, rw, rh, cfg.orient);

    // Save GL texture binding cleanly (zero state pollution!)
    GLint prevActive = GL_TEXTURE0;
    GLint prevTex2D = 0;
    ::glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    ::glActiveTexture(GL_TEXTURE0);
    ::glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex2D);
    ::glBindTexture(GL_TEXTURE_2D, tex.texId);

    // Upload mip 0 + downsampled mips 1..2 (cockpit clusters sit close to camera)
    const int maxLvl = std::min(2, tex.maxMipLevel);
    const uint8_t* curSrc = g_orientedRgba;
    int curW = rw;
    int curH = rh;
    int curX = rx;
    int curY = ry;

    for (int lvl = 0; lvl <= maxLvl; ++lvl) {
        if (curW < 4 || curH < 4 || (curX & 3) != 0 || (curY & 3) != 0 ||
            (curW & 3) != 0 || (curH & 3) != 0) {
            break;
        }
        const int dxtBytes = encodeRgbaToDxt1(curSrc, curW, curH, g_dxtScratch);
        ::glCompressedTexSubImage2D(GL_TEXTURE_2D, lvl, curX, curY, curW, curH,
                                    tex.internalformat, dxtBytes, g_dxtScratch);
        if (lvl < maxLvl && (curW >= 8) && (curH >= 8)) {
            uint8_t* nextDst = (lvl == 0) ? g_mipRgbaA : ((lvl == 1) ? g_mipRgbaB : g_mipRgbaA);
            downsample2x(curSrc, curW, curH, nextDst);
            curSrc = nextDst;
            curW >>= 1;
            curH >>= 1;
            curX >>= 1;
            curY >>= 1;
        } else {
            break;
        }
    }

    ::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex2D));
    ::glActiveTexture(static_cast<GLenum>(prevActive));

    if (!tex.loggedFirstUpload) {
        const GLenum err = ::glGetError();
        mutexLock(&g_dashMutex);
        g_latched.loggedFirstUpload = true;
        mutexUnlock(&g_dashMutex);
        char msg[192];
        std::snprintf(msg, sizeof(msg),
                      "car=%s tex=%u rect=[%d,%d,%d,%d] mips=0..%d spd=%.1f gear=%d rpm=%d err=0x%x",
                      cfg.carId, tex.texId, rx, ry, rw, rh, maxLvl,
                      static_cast<double>(spd), gear, rpm, static_cast<unsigned>(err));
        appendGuestBootLine(kDashLogPath, "live-dash-hud-active", 0, tex.texId, msg);
    }
}

}  // namespace rr3
