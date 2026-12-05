#pragma once

#include <cmath>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rr3 {
namespace platform {

enum class ResolutionMode : int {
    Auto = 0,     // 1920x1080 when Docked, 1280x720 when Handheld
    Res720p = 1,  // Always 1280x720
    Res1080p = 2, // Always 1920x1080 (supersampled in Handheld)
};

enum class RumbleLevel : int {
    Off = 0,
    Low = 1,
    Medium = 2,
    High = 3,
};

enum class GraphicsPreset : int {
    Default = 0,     // Keep stock AndroidHigh + rr3-settings.txt overrides only
    IosPro = 1,      // iPad6,8 iOS Pro lighting/HDR/planar/shadows + AF + 4x MSAA
    SwitchUltra = 2, // Signature Switch Ultra: SimRigTV A-LOD + 2048 livery + 190/190 shaders + 16x AF + HDR/Planar/AO/DoF + 4x MSAA
    UltraExp = 3,    // Ceiling Ultra+: all car/opponent/wheel/mipmap LODs locked to A/0 + 4096 custom livery + host 16x AF + 4x EGL MSAA
};

enum class CasSharpenLevel : int {
    Off = 0,
    Low = 1,
    High = 2,
};

struct SwitchSettings {
    ResolutionMode resolutionMode{ResolutionMode::Auto};
    RumbleLevel rumbleLevel{RumbleLevel::Medium};
    bool gyroEnabled{false};
    int gyroSensitivityPct{100};  // 40..200
    int gyroDeadzonePct{4};       // 0..20
    bool gyroInvert{false};
    GraphicsPreset graphicsPreset{GraphicsPreset::SwitchUltra};
    CasSharpenLevel casSharpen{CasSharpenLevel::Low};
    char playerName[64]{};        // Custom UTF-8 profile name (empty = Guest default)
};

inline size_t sanitizePlayerName(const char* raw, char* out, size_t outSize) {
    if (out == nullptr || outSize == 0) return 0;
    out[0] = '\0';
    if (raw == nullptr) return 0;

    while (*raw != '\0' && std::isspace(static_cast<unsigned char>(*raw))) {
        ++raw;
    }
    const size_t rawLen = std::strlen(raw);
    size_t trimEnd = rawLen;
    while (trimEnd > 0 &&
           std::isspace(static_cast<unsigned char>(raw[trimEnd - 1]))) {
        --trimEnd;
    }

    size_t dst = 0;
    for (size_t i = 0; i < trimEnd && dst + 1 < outSize; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x20u || c == 0x7Fu) {
            continue;
        }
        out[dst++] = static_cast<char>(c);
    }
    // Avoid truncating mid-UTF-8 codepoint if the buffer filled up.
    if (dst > 0 && trimEnd > 0 && dst + 1 == outSize) {
        const unsigned char last = static_cast<unsigned char>(out[dst - 1]);
        if ((last & 0x80u) != 0u) {
            size_t seqStart = dst - 1;
            while (seqStart > 0 &&
                   (static_cast<unsigned char>(out[seqStart]) & 0xC0u) == 0x80u) {
                --seqStart;
            }
            const unsigned char lead =
                static_cast<unsigned char>(out[seqStart]);
            size_t expected = 1;
            if ((lead & 0xE0u) == 0xC0u) expected = 2;
            else if ((lead & 0xF0u) == 0xE0u) expected = 3;
            else if ((lead & 0xF8u) == 0xF0u) expected = 4;
            if (dst - seqStart < expected) {
                dst = seqStart;
            }
        }
    }
    while (dst > 0 &&
           std::isspace(static_cast<unsigned char>(out[dst - 1]))) {
        --dst;
    }
    out[dst] = '\0';
    return dst;
}

inline void formatPlayerNameAsciiPreview(const char* utf8, char* out,
                                         size_t outSize) {
    if (out == nullptr || outSize == 0) return;
    if (utf8 == nullptr || utf8[0] == '\0') {
        std::snprintf(out, outSize, "%s", "DEFAULT (GUEST)");
        return;
    }
    bool asciiOnly = true;
    size_t len = 0;
    for (; utf8[len] != '\0'; ++len) {
        const unsigned char c = static_cast<unsigned char>(utf8[len]);
        if (c < 0x20u || c > 0x7Eu) {
            asciiOnly = false;
        }
    }
    if (!asciiOnly) {
        std::snprintf(out, outSize, "%s", "CUSTOM (UTF-8)");
        return;
    }
    constexpr size_t kMaxShown = 18;
    if (len <= kMaxShown || outSize <= 5) {
        const size_t copyLen = (len < outSize - 1) ? len : (outSize - 1);
        std::memcpy(out, utf8, copyLen);
        out[copyLen] = '\0';
        return;
    }
    const size_t keep = (outSize - 4 < 15) ? (outSize - 4) : 15;
    std::memcpy(out, utf8, keep);
    std::memcpy(out + keep, "...", 4);
}

inline int clampInt(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline float clampFloat(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline const char* resolutionModeName(ResolutionMode mode) {
    switch (mode) {
        case ResolutionMode::Res720p: return "720p";
        case ResolutionMode::Res1080p: return "1080p";
        case ResolutionMode::Auto:
        default: return "auto";
    }
}

inline const char* resolutionModeDisplayName(ResolutionMode mode) {
    switch (mode) {
        case ResolutionMode::Res720p: return "720P LOCKED";
        case ResolutionMode::Res1080p: return "1080P FORCED";
        case ResolutionMode::Auto:
        default: return "AUTO (DOCK 1080P)";
    }
}

inline const char* rumbleLevelName(RumbleLevel lvl) {
    switch (lvl) {
        case RumbleLevel::Off: return "off";
        case RumbleLevel::Low: return "low";
        case RumbleLevel::High: return "high";
        case RumbleLevel::Medium:
        default: return "medium";
    }
}

inline const char* rumbleLevelDisplayName(RumbleLevel lvl) {
    switch (lvl) {
        case RumbleLevel::Off: return "OFF";
        case RumbleLevel::Low: return "LOW";
        case RumbleLevel::High: return "HIGH";
        case RumbleLevel::Medium:
        default: return "MEDIUM";
    }
}

inline const char* graphicsPresetName(GraphicsPreset preset) {
    switch (preset) {
        case GraphicsPreset::Default: return "default";
        case GraphicsPreset::IosPro: return "ios";
        case GraphicsPreset::UltraExp: return "ultra_exp";
        case GraphicsPreset::SwitchUltra:
        default: return "ultra";
    }
}

inline const char* graphicsPresetDisplayName(GraphicsPreset preset) {
    switch (preset) {
        case GraphicsPreset::Default: return "STOCK / CFG";
        case GraphicsPreset::IosPro: return "IOS PRO";
        case GraphicsPreset::UltraExp: return "ULTRA+ (EXP)";
        case GraphicsPreset::SwitchUltra:
        default: return "SWITCH ULTRA";
    }
}

inline const char* casSharpenName(CasSharpenLevel lvl) {
    switch (lvl) {
        case CasSharpenLevel::Off: return "off";
        case CasSharpenLevel::High: return "high";
        case CasSharpenLevel::Low:
        default: return "low";
    }
}

inline const char* casSharpenDisplayName(CasSharpenLevel lvl) {
    switch (lvl) {
        case CasSharpenLevel::Off: return "OFF";
        case CasSharpenLevel::High: return "HIGH (CAS)";
        case CasSharpenLevel::Low:
        default: return "LOW (CAS)";
    }
}

inline float casSharpenStrength(CasSharpenLevel lvl) {
    switch (lvl) {
        case CasSharpenLevel::Off: return 0.0f;
        case CasSharpenLevel::High: return 0.85f;
        case CasSharpenLevel::Low:
        default: return 0.45f;
    }
}

inline float rumbleLevelScale(RumbleLevel lvl) {
    switch (lvl) {
        case RumbleLevel::Off: return 0.0f;
        case RumbleLevel::Low: return 0.40f;
        case RumbleLevel::Medium: return 0.75f;
        case RumbleLevel::High: return 1.00f;
        default: return 0.75f;
    }
}

inline void resolveTargetSurfaceSize(ResolutionMode mode, bool isDocked,
                                     int* outW, int* outH) {
    int w = 1280;
    int h = 720;
    if (mode == ResolutionMode::Res1080p ||
        (mode == ResolutionMode::Auto && isDocked)) {
        w = 1920;
        h = 1080;
    }
    if (outW != nullptr) *outW = w;
    if (outH != nullptr) *outH = h;
}

inline bool parseSwitchBool(const char* raw) {
    if (raw == nullptr) return false;
    while (*raw != '\0' && std::isspace(static_cast<unsigned char>(*raw))) {
        ++raw;
    }
    return raw[0] == '1' || raw[0] == 't' || raw[0] == 'T' ||
           raw[0] == 'y' || raw[0] == 'Y' ||
           ((raw[0] == 'o' || raw[0] == 'O') &&
            (raw[1] == 'n' || raw[1] == 'N'));
}

inline void parseSwitchConfigLine(const char* line, SwitchSettings& cfg) {
    if (line == nullptr) return;
    while (*line != '\0' && std::isspace(static_cast<unsigned char>(*line))) {
        ++line;
    }
    if (*line == '\0' || *line == '#' || *line == ';') {
        return;
    }
    const char* eq = std::strchr(line, '=');
    if (eq == nullptr || eq == line) {
        return;
    }
    char key[48]{};
    size_t klen = 0;
    for (const char* p = line; p < eq && klen + 1 < sizeof(key); ++p) {
        if (!std::isspace(static_cast<unsigned char>(*p))) {
            key[klen++] = static_cast<char>(
                std::tolower(static_cast<unsigned char>(*p)));
        }
    }
    key[klen] = '\0';

    const char* val = eq + 1;
    while (*val != '\0' && std::isspace(static_cast<unsigned char>(*val))) {
        ++val;
    }
    if (std::strcmp(key, "player_name") == 0 ||
        std::strcmp(key, "driver_name") == 0 ||
        std::strcmp(key, "username") == 0 ||
        std::strcmp(key, "name") == 0) {
        size_t len = std::strlen(val);
        while (len > 0 && (val[len - 1] == '\r' || val[len - 1] == '\n' ||
                           std::isspace(static_cast<unsigned char>(val[len - 1])))) {
            --len;
        }
        if (len >= 2 &&
            ((val[0] == '"' && val[len - 1] == '"') ||
             (val[0] == '\'' && val[len - 1] == '\''))) {
            ++val;
            len -= 2;
        }
        char rawName[128]{};
        if (len >= sizeof(rawName)) {
            len = sizeof(rawName) - 1;
        }
        std::memcpy(rawName, val, len);
        rawName[len] = '\0';
        sanitizePlayerName(rawName, cfg.playerName, sizeof(cfg.playerName));
        return;
    }
    char vbuf[48]{};
    size_t vlen = 0;
    while (val[vlen] != '\0' && val[vlen] != '#' && val[vlen] != ';' &&
           !std::isspace(static_cast<unsigned char>(val[vlen])) &&
           vlen + 1 < sizeof(vbuf)) {
        vbuf[vlen] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(val[vlen])));
        ++vlen;
    }
    vbuf[vlen] = '\0';

    if (std::strcmp(key, "resolution") == 0 || std::strcmp(key, "res") == 0 ||
        std::strcmp(key, "docked_res") == 0) {
        if (std::strcmp(vbuf, "720p") == 0 || std::strcmp(vbuf, "720") == 0 ||
            std::strcmp(vbuf, "handheld") == 0) {
            cfg.resolutionMode = ResolutionMode::Res720p;
        } else if (std::strcmp(vbuf, "1080p") == 0 ||
                   std::strcmp(vbuf, "1080") == 0 ||
                   std::strcmp(vbuf, "docked") == 0) {
            cfg.resolutionMode = ResolutionMode::Res1080p;
        } else {
            cfg.resolutionMode = ResolutionMode::Auto;
        }
    } else if (std::strcmp(key, "rumble") == 0 ||
               std::strcmp(key, "hd_rumble") == 0) {
        if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "0") == 0 ||
            std::strcmp(vbuf, "none") == 0) {
            cfg.rumbleLevel = RumbleLevel::Off;
        } else if (std::strcmp(vbuf, "low") == 0 || std::strcmp(vbuf, "1") == 0) {
            cfg.rumbleLevel = RumbleLevel::Low;
        } else if (std::strcmp(vbuf, "high") == 0 ||
                   std::strcmp(vbuf, "3") == 0 ||
                   std::strcmp(vbuf, "max") == 0) {
            cfg.rumbleLevel = RumbleLevel::High;
        } else {
            cfg.rumbleLevel = RumbleLevel::Medium;
        }
    } else if (std::strcmp(key, "gyro") == 0 ||
               std::strcmp(key, "gyro_steer") == 0) {
        cfg.gyroEnabled = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "gyro_sensitivity") == 0 ||
               std::strcmp(key, "gyro_sens") == 0) {
        const int parsed = std::atoi(vbuf);
        if (parsed > 0) {
            cfg.gyroSensitivityPct = clampInt(parsed, 40, 200);
        }
    } else if (std::strcmp(key, "gyro_deadzone") == 0) {
        const int parsed = std::atoi(vbuf);
        cfg.gyroDeadzonePct = clampInt(parsed, 0, 20);
    } else if (std::strcmp(key, "gyro_invert") == 0) {
        cfg.gyroInvert = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "graphics") == 0 ||
               std::strcmp(key, "quality") == 0 ||
               std::strcmp(key, "gfx_preset") == 0) {
        if (std::strcmp(vbuf, "default") == 0 ||
            std::strcmp(vbuf, "stock") == 0 ||
            std::strcmp(vbuf, "auto") == 0 ||
            std::strcmp(vbuf, "high") == 0) {
            cfg.graphicsPreset = GraphicsPreset::Default;
        } else if (std::strcmp(vbuf, "ios") == 0 ||
                   std::strcmp(vbuf, "ipad") == 0 ||
                   std::strcmp(vbuf, "iphone") == 0 ||
                   std::strcmp(vbuf, "pro") == 0) {
            cfg.graphicsPreset = GraphicsPreset::IosPro;
        } else if (std::strcmp(vbuf, "ultra_exp") == 0 ||
                   std::strcmp(vbuf, "ultraexp") == 0 ||
                   std::strcmp(vbuf, "ultra+") == 0 ||
                   std::strcmp(vbuf, "extreme") == 0 ||
                   std::strcmp(vbuf, "exp") == 0) {
            cfg.graphicsPreset = GraphicsPreset::UltraExp;
        } else {
            cfg.graphicsPreset = GraphicsPreset::SwitchUltra;
        }
    } else if (std::strcmp(key, "cas_sharpen") == 0 ||
               std::strcmp(key, "sharpen") == 0 ||
               std::strcmp(key, "cas") == 0) {
        if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "0") == 0 ||
            std::strcmp(vbuf, "none") == 0 || std::strcmp(vbuf, "false") == 0) {
            cfg.casSharpen = CasSharpenLevel::Off;
        } else if (std::strcmp(vbuf, "high") == 0 || std::strcmp(vbuf, "2") == 0 ||
                   std::strcmp(vbuf, "max") == 0 || std::strcmp(vbuf, "strong") == 0) {
            cfg.casSharpen = CasSharpenLevel::High;
        } else {
            cfg.casSharpen = CasSharpenLevel::Low;
        }
    }
}

inline size_t formatSwitchConfig(const SwitchSettings& cfg, char* buf,
                                 size_t bufSize) {
    if (buf == nullptr || bufSize == 0) return 0;
    const int n = std::snprintf(
        buf, bufSize,
        "# Real Racing 3 Switch Platform Configuration\n"
        "# Edited automatically by the in-game Switch menu (L + R + Minus).\n"
        "resolution=%s\n"
        "rumble=%s\n"
        "gyro=%s\n"
        "gyro_sensitivity=%d\n"
        "gyro_deadzone=%d\n"
        "gyro_invert=%d\n"
        "graphics=%s\n"
        "cas_sharpen=%s\n"
        "player_name=%s\n",
        resolutionModeName(cfg.resolutionMode),
        rumbleLevelName(cfg.rumbleLevel),
        cfg.gyroEnabled ? "on" : "off",
        clampInt(cfg.gyroSensitivityPct, 40, 200),
        clampInt(cfg.gyroDeadzonePct, 0, 20),
        cfg.gyroInvert ? 1 : 0,
        graphicsPresetName(cfg.graphicsPreset),
        casSharpenName(cfg.casSharpen),
        cfg.playerName);
    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    return static_cast<size_t>(n) >= bufSize ? bufSize - 1u
                                             : static_cast<size_t>(n);
}

// ---------------------------------------------------------------------------
// Zero-drift SixAxis gyro steering math
//
// Uses the Switch IMU gravity vector (acceleration in G) so tilt angle never
// accumulates yaw/roll drift over long races, blended lightly with roll rate
// (angular_velocity.z) for immediate turn-in responsiveness.
//
// Switch handheld / Pro Controller axes facing the player:
//   +X = right edge, +Y = top/forward edge, +Z = facing out of screen.
// Tilting the left side down (steering LEFT) projects gravity onto -X
// (accelX < 0); tilting right side down (steering RIGHT) gives accelX > 0.
// Full lock at 100% sensitivity corresponds to ~38 degrees (~0.663 rad).
// ---------------------------------------------------------------------------
struct GyroSteerInput {
    float accelX{0.0f};
    float accelY{-1.0f};
    float accelZ{0.0f};
    float gyroZ{0.0f};
};

inline float computeGyroSteering(const GyroSteerInput& in, int sensitivityPct,
                                 int deadzonePct, bool invert) {
    const float yzMag = std::sqrt(in.accelY * in.accelY + in.accelZ * in.accelZ);
    const float totalMag = std::sqrt(in.accelX * in.accelX + yzMag * yzMag);
    if (totalMag < 0.15f) {
        return 0.0f;
    }
    const float rollRad = std::atan2(in.accelX, yzMag > 0.05f ? yzMag : 0.05f);
    // Light angular-velocity lead for crisp corner entry without oscillation.
    const float leadRad = rollRad + clampFloat(in.gyroZ, -2.0f, 2.0f) * 0.035f;
    constexpr float kBaseFullLockRad = 0.663f;  // ~38 degrees
    const float sens =
        static_cast<float>(clampInt(sensitivityPct, 40, 200)) / 100.0f;
    float norm = (leadRad / kBaseFullLockRad) * sens;
    norm = clampFloat(norm, -1.0f, 1.0f);

    const float dz =
        static_cast<float>(clampInt(deadzonePct, 0, 20)) / 100.0f;
    const float mag = std::fabs(norm);
    if (mag <= dz) {
        return 0.0f;
    }
    const float rescaled = clampFloat((mag - dz) / (1.0f - dz), 0.0f, 1.0f);
    // Mild non-linear response (u^1.20) for steady straights & brisk hairpins.
    const float curved = std::pow(rescaled, 1.20f);
    float steer = (norm < 0.0f) ? -curved : curved;
    if (invert) {
        steer = -steer;
    }
    return clampFloat(steer, -1.0f, 1.0f);
}

// ---------------------------------------------------------------------------
// Telemetry-driven Switch HD Rumble synthesis
// ---------------------------------------------------------------------------
struct RumbleTelemetry {
    bool inRace{false};
    bool pausedOrOverlay{false};
    float speedNorm{0.0f};     // 0..1
    float decelSpike{0.0f};    // 0..1 (sudden impact / wall hit)
    float offTrackNorm{0.0f};  // 0..1 (curb / gravel / barrier proximity)
    float brakeInput{0.0f};    // 0..1
    float throttleInput{0.0f}; // 0..1
    float impactDecay{0.0f};   // 0..1 (decaying collision envelope)
    uint32_t frameTick{0};
};

struct RumbleOutput {
    float ampLow{0.0f};
    float freqLow{160.0f};
    float ampHigh{0.0f};
    float freqHigh{320.0f};
};

inline RumbleOutput computeRacingRumble(const RumbleTelemetry& t,
                                        RumbleLevel level) {
    RumbleOutput out{};
    const float scale = rumbleLevelScale(level);
    if (scale <= 0.0f || !t.inRace || t.pausedOrOverlay) {
        return out;
    }
    const float speed = clampFloat(t.speedNorm, 0.0f, 1.0f);
    const float impact =
        clampFloat(t.decelSpike > t.impactDecay ? t.decelSpike : t.impactDecay,
                   0.0f, 1.0f);
    const float offTrack = clampFloat(t.offTrackNorm, 0.0f, 1.0f);
    const float brake = clampFloat(t.brakeInput, 0.0f, 1.0f);
    const float throttle = clampFloat(t.throttleInput, 0.0f, 1.0f);

    float lowAmp = 0.0f;
    float highAmp = 0.0f;
    float lowFreq = 160.0f;
    float highFreq = 320.0f;

    // 1. Subtle high-speed road / engine hum under throttle.
    if (speed > 0.12f && throttle > 0.15f) {
        const float hum = speed * speed * throttle;
        lowAmp = hum * 0.05f;
        highAmp = hum * 0.07f;
        highFreq = 260.0f + speed * 110.0f;
    }

    // 2. Hard braking / ABS tire scrub.
    if (brake > 0.20f && speed > 0.18f) {
        const float pulse = ((t.frameTick & 3u) < 2u) ? 1.0f : 0.65f;
        const float b = brake * speed * pulse;
        if (b * 0.22f > lowAmp) {
            lowAmp = b * 0.22f;
            lowFreq = 155.0f;
        }
        if (b * 0.26f > highAmp) {
            highAmp = b * 0.26f;
            highFreq = 315.0f;
        }
    }

    // 3. Curbs / off-track rumble strips.
    if (offTrack > 0.05f && speed > 0.08f) {
        const float ripple = ((t.frameTick / 2u) & 1u) ? 1.0f : 0.45f;
        const float curb = offTrack * (0.35f + 0.65f * speed) * ripple;
        if (curb * 0.42f > lowAmp) {
            lowAmp = curb * 0.42f;
            lowFreq = 140.0f;
        }
        if (curb * 0.48f > highAmp) {
            highAmp = curb * 0.48f;
            highFreq = 295.0f;
        }
    }

    // 4. Collision / wall impact impulse (strongest priority).
    if (impact > 0.05f) {
        const float impLow = impact * 0.82f;
        const float impHigh = impact * 0.58f;
        if (impLow > lowAmp) {
            lowAmp = impLow;
            lowFreq = 110.0f;
        }
        if (impHigh > highAmp) {
            highAmp = impHigh;
            highFreq = 235.0f;
        }
    }

    out.ampLow = clampFloat(lowAmp * scale, 0.0f, 0.90f);
    out.ampHigh = clampFloat(highAmp * scale, 0.0f, 0.90f);
    out.freqLow = lowFreq;
    out.freqHigh = highFreq;
    return out;
}

// ---------------------------------------------------------------------------
// RR3 keyboard input sanitization (mirrors MainActivity.java:740-766)
// ---------------------------------------------------------------------------
inline size_t filterKeyboardText(const char* raw, char* out, size_t outSize,
                                 int maxLength, bool uppercaseOnly,
                                 bool alphaNumericOnly, bool isPassword) {
    if (out == nullptr || outSize == 0) return 0;
    out[0] = '\0';
    if (raw == nullptr) return 0;

    size_t maxChars = outSize - 1u;
    if (maxLength > 0 && static_cast<size_t>(maxLength) < maxChars) {
        maxChars = static_cast<size_t>(maxLength);
    }

    size_t dst = 0;
    for (size_t i = 0; raw[i] != '\0' && dst < maxChars; ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x20u && c != '\t') {
            continue;
        }
        if (alphaNumericOnly) {
            if (!std::isalnum(c)) {
                continue;
            }
        } else if (isPassword) {
            if (!std::isalnum(c) && !std::isspace(c)) {
                continue;
            }
        }
        if (uppercaseOnly && c >= 'a' && c <= 'z') {
            c = static_cast<unsigned char>(c - ('a' - 'A'));
        }
        out[dst++] = static_cast<char>(c);
    }
    out[dst] = '\0';
    return dst;
}

}  // namespace platform

// ---------------------------------------------------------------------------
// Switch runtime platform bridge (implemented in switch_platform.cpp)
// ---------------------------------------------------------------------------
void initSwitchPlatform();
void shutdownSwitchPlatform();

const platform::SwitchSettings& switchPlatformSettings();
void updateSwitchPlatformSettings(const platform::SwitchSettings& settings,
                                  bool saveToDisk);
void resolveSwitchStartupSurfaceSize(int* outWidth, int* outHeight);

bool switchPlatformIsDocked();
bool switchPlatformIsSuspended();
bool switchPlatformExitRequested();
void requestSwitchPlatformExit();
void serviceSwitchPlatformLifecycle(void* jniEnv, void* activityObject,
                                    unsigned long long frame);

void updateSwitchRumble(const void* padHandle, bool inRace,
                        bool pausedOrOverlay, float speedNorm,
                        float decelSpike, float offTrackNorm,
                        float brakeInput, float throttleInput,
                        unsigned long long frame);
void triggerSwitchRumblePulse(const void* padHandle, float strength,
                              unsigned frames);
void stopSwitchRumble();

bool sampleSwitchGyro(const void* padHandle, float* outSteerAxis,
                      float* outAccelX, float* outAccelY, float* outAccelZ);
void setGuestAccelEnabled(bool enabled);
bool guestAccelEnabled();

void queueSwitchKeyboardRequest(uint64_t callbackPtr, int maxLength,
                                bool uppercaseOnly, bool alphaNumericOnly,
                                bool isPassword, const char* initialText);
void cancelSwitchKeyboardRequest();
bool switchKeyboardActive();
bool serviceSwitchKeyboardRequest(void* jniEnv, void* activityObject,
                                  unsigned long long frame);
bool promptSwitchTextInput(const char* headerText, const char* subText,
                           char* inOutText, size_t outSize, int maxLength);

}  // namespace rr3
