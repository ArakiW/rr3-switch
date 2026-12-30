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

enum class SmokeLevel : int {
    Original = 0,
    Enhanced = 1,
    Thick = 2,
    DriftMax = 3,
};

enum class NextLookStyle : int {
    Off = 0,     // Pure stock RR3 color grading
    Next = 1,    // Real Racing Next crisp neutral-cool realism [default]
    Cinema = 2,  // Motorsport film teal-orange grading
    Vivid = 3,   // Punchy high-vibrance racing clarity
};

enum class AcesToneMapLevel : int {
    Off = 0,
    Standard = 1,  // White-normalized ACES filmic rolloff (0.55 blend)
    Strong = 2,    // Full ACES filmic contrast & highlight rolloff (0.90 blend)
};

enum class BloomLevel : int {
    Off = 0,
    Soft = 1,
    Cinema = 2,
    Strong = 3,
};

enum class ClearcoatLevel : int {
    Off = 0,       // Stock RR3 car paint & glass shader
    Enhanced = 1,  // Dual-layer Schlick Fresnel automotive clearcoat [default]
    Mirror = 2,    // Showroom liquid-glass mirror glaze reflections
};

enum class TrackSurfaceMode : int {
    Dry = 0,   // Stock matte track asphalt
    Damp = 1,  // Subtle motorsport rubber-sheen specular [default]
    Wet = 2,   // Rain-soaked pseudo-RT mirror puddle reflections
};

enum class FakeGiLevel : int {
    Off = 0,
    Natural = 1,  // Subtle cool sky bounce in shadowed crevices [default]
    Sky = 2,      // Stronger Real Racing Next ambient sky fill
};

enum class MetalPbrLevel : int {
    Off = 0,      // Stock plastic-like diffuse on rollcages, fences & guardrails
    Realism = 1,  // True PBR metallic steel rollcages, galvanized fences & guardrails [default]
    Chrome = 2,   // Stronger brushed-chrome & sunlit steel glints
};

enum class SsaoLevel : int {
    Off = 0,      // Disabled
    Standard = 1, // Half-res live depth-buffer contact SSAO + distant aerial depth [default]
    Strong = 2,   // Deeper showroom/motorsport crevice occlusion
};

enum class SsrMode : int {
    Off = 0,      // Disabled
    WetOnly = 1,  // Active on Wet Mirror track surface [default]
    Always = 2,   // Active on Damp/Wet asphalt & showroom floor
};

enum class SwitchBindButton : int {
    None = 0,
    ZR = 1,
    ZL = 2,
    R = 3,
    L = 4,
    SR = 5,     // Joy-Con Wheel right trigger (LeftSR | RightSR)
    SL = 6,     // Joy-Con Wheel left trigger  (LeftSL | RightSL)
    A = 7,
    B = 8,
    X = 9,
    Y = 10,
    DpadUp = 11,
    DpadDown = 12,
    DpadLeft = 13,
    DpadRight = 14,
    L3 = 15,
    R3 = 16,
    Plus = 17,
    Minus = 18,
    Count = 19,
};

enum class JoyConWheelOrientation : int {
    Upright = 0,         // Handheld / Pro Controller / Joy-Dual
    HorizontalLeft = 1,  // Single Left Joy-Con in official Switch Joy-Con Wheel
    HorizontalRight = 2, // Single Right Joy-Con in official Switch Joy-Con Wheel
};

enum class OverlayLanguage : int {
    ZhHans = 0,  // Simplified Chinese (简体中文)
    ZhHant = 1,  // Traditional Chinese (繁體中文)
    En = 2,      // English
    Ja = 3,      // Japanese (日本語)
};

enum class ChaseCamStyle : int {
    Stock = 0,        // Stock RR3 Chase Camera
    Nfs19Dynamic = 1, // NFS 2015 Dynamic Drift Chase Camera (low stance + drift swing + speed FOV)
    Nfs19LowWide = 2, // NFS 2015 Ultra-Low Wide Rear-Quarter Drift Camera
};

enum class DriftPhysicsMode : int {
    Stock = 0,       // Stock RR3 RWD/AWD handling physics (+ live surface/weather grip)
    StreetDrift = 1, // Sport Slide / controllable street drift (progressive breakaway + catch cushion)
    ProDrift = 2,    // Pro high-angle RWD drift (wide slip window + countersteer hold + exit thrust)
    RallyLoose = 3,  // Rally loose-surface drift (Scandinavian flick + AWD gravel/dirt poise)
};

enum class WiperMode : int {
    Auto = 0, // Automatic dual-arc windshield wipers in Rain / Storm cockpit view
    Fast = 1, // Fast continuous dual-arc wipers in Rain / Storm cockpit view
    Off = 2,  // Wipers disabled (pure rain beads + airflow rivulets on windshield)
};

enum class WeatherMode : int {
    Auto = 0,         // Off / track default daylight
    Clear = 1,        // Crisp clear daylight
    Sunset = 2,       // Golden sunset & crimson-violet dusk glow (夕阳晚霞)
    Windy = 3,        // Gusting wind overcast sky + wind streaks/dust (刮风阴天)
    Rain = 4,         // Rain streaks + wet lens drops + wet SSR + 0.88x wet grip (降雨)
    Thunderstorm = 5, // Heavy storm + wind + lightning bolts + thunder SFX + 0.80x grip (雷暴雨)
    Cycle = 6,        // Smooth dynamic weather & TOD cycle (动态轮换)
};

constexpr int kCustomRaceModeCount = 11;
// 0=Hotlap TT, 1=1-Lap TT, 2=Cup, 3=Elimination, 4=Head-to-Head, 5=Endurance,
// 6=Speed Record, 7=Autocross, 8=Speed Snap, 9=Hunter, 10=Sandbox Free Run

constexpr int kCustomOpponentPresetCount = 5;
// 0=Auto Class, 1=One-Make (Same Car), 2=GT3/Supercars, 3=Hypercars/LMP, 4=Custom IDs

struct SwitchSettings {
    ResolutionMode resolutionMode{ResolutionMode::Auto};
    RumbleLevel rumbleLevel{RumbleLevel::Medium};
    bool gyroEnabled{false};
    int gyroSensitivityPct{100};  // 40..200
    int gyroDeadzonePct{4};       // 0..20
    bool gyroInvert{false};
    GraphicsPreset graphicsPreset{GraphicsPreset::SwitchUltra};
    CasSharpenLevel casSharpen{CasSharpenLevel::Low};
    SmokeLevel smokeLevel{SmokeLevel::Enhanced};
    NextLookStyle nextStyle{NextLookStyle::Next};
    AcesToneMapLevel acesToneMap{AcesToneMapLevel::Standard};
    BloomLevel bloomLevel{BloomLevel::Cinema};
    ClearcoatLevel clearcoatLevel{ClearcoatLevel::Enhanced};
    TrackSurfaceMode trackSurface{TrackSurfaceMode::Damp};
    FakeGiLevel fakeGiLevel{FakeGiLevel::Natural};
    MetalPbrLevel metalPbrLevel{MetalPbrLevel::Realism};
    SsaoLevel ssaoLevel{SsaoLevel::Standard};
    SsrMode ssrMode{SsrMode::WetOnly};
    bool fxaaEnabled{true};       // Built-in FXAA 3.11 edge AA before CAS
    char playerName[64]{};        // Custom UTF-8 profile name (empty = Guest default)

    // v0.28.0 / v0.41.7 additions: 4-language UI (ZhHans/ZhHant/En/Ja), Reward Multiplier,
    // Manual Shift, Right-Stick Linear Pedal, Joy-Con Wheel Mode, Steering Curve, Custom Keymap.
    bool overlayChinese{true};
    OverlayLanguage overlayLanguage{OverlayLanguage::ZhHans};
    int rewardMultiplier{1};      // 1, 2, 5, 10, 20, 50, 100
    bool unlockAllContent{false}; // L+R+- toggle: full career/PR/car/livery unlock (default OFF = linear progression; Store IAP always free)
    bool manualTransmission{false};
    bool rightStickPedal{false};
    bool joyconWheelMode{false};
    int steerDeadzonePct{12};     // 0..25
    int steerCurvePct{100};       // 100..200 (1.00 .. 2.00 exponent)
    SwitchBindButton keyThrottle{SwitchBindButton::ZR};
    SwitchBindButton keyBrake{SwitchBindButton::ZL};
    SwitchBindButton keyUpshift{SwitchBindButton::R};
    SwitchBindButton keyDownshift{SwitchBindButton::L};
    SwitchBindButton keyCamera{SwitchBindButton::Y};
    SwitchBindButton keyRearView{SwitchBindButton::B};
    SwitchBindButton keyPause{SwitchBindButton::Plus};
    bool videoCaptureEnabled{true};  // Native 30s Album capture (Manual TransferMemory)
    int recordDurationSec{180};      // Custom grc:d SD MKV duration: 60/180/300/600/0(unlimited)

    // v0.33.0 additions: AC Mod Overlay & Standalone Time Trial Mode
    char activeCarMod[64]{};         // Active AC car mod ID (empty = stock)
    char activeTrackMod[64]{};       // Active AC track mod ID (empty = stock)
    bool timeTrialHudEnabled{true};  // Live top-center lap/sector/delta HUD in Time Trial / Custom Race
    bool timeTrialContinuous{true};  // true = Continuous Hotlap (SANDBOX), false = Native 1-Lap TT
    bool timeTrialAutoModCar{true};  // Auto-select active Car Mod's donor car on launch
    int timeTrialTrackId{22};        // Selected track ID (default 22 = Brands Hatch Indy)

    // v0.40.0 / v0.42.0 additions: Full Custom Race Mode + NFS 2015 Chase Cam + Drift Physics
    int customRaceMode{0};           // 0..10 (Hotlap, 1-Lap TT, Cup, Elim, H2H, Endur, SpdRec, AutoX, SpdSnap, Hunter, Sandbox)
    int customRaceLaps{3};           // 1..99 (UI cycles 1, 2, 3, 5, 8, 10, 15, 20)
    int customRaceOpponents{15};     // 0..21 AI opponents (total grid 1..22)
    int customRaceGridPos{8};        // 1..22 starting grid position (1=Pole, 8=P8, 0=Last)
    bool customRaceDrafting{false};  // Slipstreaming / Drafting ON/OFF across all modes
    int customRaceOpponentPreset{0}; // 0=Auto Class, 1=One-Make, 2=GT3/Supercars, 3=Hypercars, 4=Custom IDs
    char customRaceOpponentIds[96]{"609,155,156,6,2"}; // Comma-separated RR3 Car IDs when preset==4
    ChaseCamStyle chaseCamStyle{ChaseCamStyle::Stock};
    int nfsCamDistPct{100};          // 65..140 (percentage of NFS 19 chase distance)
    int nfsCamHeightPct{100};        // 65..140 (percentage of NFS 19 chase height)
    int nfsCamFovOffset{0};          // -12..18 degrees added on top of NFS 19 FOV
    int nfsCamDriftSwingPct{100};    // 0..150 (0% = rigid lock, 150% = wild outside swing)
    int nfsCamRollPct{100};          // 0..150 (Dutch camera roll & drift pull-in intensity)
    DriftPhysicsMode driftPhysicsMode{DriftPhysicsMode::Stock};
    WeatherMode weatherMode{WeatherMode::Auto};

    // v0.88.0 additions: Cockpit / First-Person Camera Customization Suite & Wiper Control
    int cockpitSeatForeCm{0};        // -8..14 cm (+ = closer to dash/windshield, cantrail-safe)
    int cockpitSeatHeightCm{0};      // -10..4 cm (+ = higher eye line, roof-safe)
    int cockpitFovOffset{0};         // -15..20 degrees (Cockpit / Bonnet / Bumper FOV offset)
    int cockpitLookApexPct{0};       // 0..150% (dynamic Look-to-Apex yaw + subtle Head Sway roll)
    WiperMode wiperMode{WiperMode::Auto};
};

inline int normalizeRecordDurationSec(int raw) {
    static constexpr int kAllowed[4] = {60, 180, 300, 600};
    if (raw <= 0) return 0;
    int best = kAllowed[0];
    int bestDist = raw - best;
    if (bestDist < 0) bestDist = -bestDist;
    for (int i = 1; i < 4; ++i) {
        int d = raw - kAllowed[i];
        if (d < 0) d = -d;
        if (d < bestDist) {
            bestDist = d;
            best = kAllowed[i];
        }
    }
    return best;
}

inline void resetDefaultKeyMap(SwitchSettings& cfg) {
    cfg.keyThrottle = SwitchBindButton::ZR;
    cfg.keyBrake = SwitchBindButton::ZL;
    cfg.keyUpshift = SwitchBindButton::R;
    cfg.keyDownshift = SwitchBindButton::L;
    cfg.keyCamera = SwitchBindButton::Y;
    cfg.keyRearView = SwitchBindButton::B;
    cfg.keyPause = SwitchBindButton::Plus;
}

inline void applyJoyConWheelPreset(SwitchSettings& cfg) {
    cfg.joyconWheelMode = true;
    cfg.gyroEnabled = true;
    if (cfg.gyroSensitivityPct < 100) {
        cfg.gyroSensitivityPct = 115;
    }
    cfg.keyThrottle = SwitchBindButton::SR;
    cfg.keyBrake = SwitchBindButton::SL;
    cfg.keyUpshift = SwitchBindButton::A;
    cfg.keyDownshift = SwitchBindButton::X;
    cfg.keyCamera = SwitchBindButton::Y;
    cfg.keyRearView = SwitchBindButton::B;
    cfg.keyPause = SwitchBindButton::Plus;
}

inline const char* switchBindButtonName(SwitchBindButton btn) {
    switch (btn) {
        case SwitchBindButton::ZR: return "zr";
        case SwitchBindButton::ZL: return "zl";
        case SwitchBindButton::R: return "r";
        case SwitchBindButton::L: return "l";
        case SwitchBindButton::SR: return "sr";
        case SwitchBindButton::SL: return "sl";
        case SwitchBindButton::A: return "a";
        case SwitchBindButton::B: return "b";
        case SwitchBindButton::X: return "x";
        case SwitchBindButton::Y: return "y";
        case SwitchBindButton::DpadUp: return "up";
        case SwitchBindButton::DpadDown: return "down";
        case SwitchBindButton::DpadLeft: return "left";
        case SwitchBindButton::DpadRight: return "right";
        case SwitchBindButton::L3: return "l3";
        case SwitchBindButton::R3: return "r3";
        case SwitchBindButton::Plus: return "plus";
        case SwitchBindButton::Minus: return "minus";
        case SwitchBindButton::None:
        default: return "none";
    }
}

inline const char* overlayLanguageName(OverlayLanguage lang) {
    switch (lang) {
        case OverlayLanguage::ZhHant: return "zh_tw";
        case OverlayLanguage::En: return "en";
        case OverlayLanguage::Ja: return "ja";
        case OverlayLanguage::ZhHans:
        default: return "zh_cn";
    }
}

inline const char* overlayLanguageDisplayName(OverlayLanguage lang) {
    switch (lang) {
        case OverlayLanguage::ZhHant: return "\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87"; // 繁體中文
        case OverlayLanguage::En: return "ENGLISH";
        case OverlayLanguage::Ja: return "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"; // 日本語
        case OverlayLanguage::ZhHans:
        default: return "\xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87"; // 简体中文
    }
}

inline OverlayLanguage parseOverlayLanguage(const char* vbuf) {
    if (vbuf == nullptr || vbuf[0] == '\0') {
        return OverlayLanguage::ZhHans;
    }
    if (std::strcmp(vbuf, "zh_tw") == 0 || std::strcmp(vbuf, "zh-tw") == 0 ||
        std::strcmp(vbuf, "zh_hk") == 0 || std::strcmp(vbuf, "zh-hk") == 0 ||
        std::strcmp(vbuf, "zh_hant") == 0 || std::strcmp(vbuf, "zh-hant") == 0 ||
        std::strcmp(vbuf, "tc") == 0 || std::strcmp(vbuf, "cht") == 0 ||
        std::strcmp(vbuf, "tw") == 0 || std::strcmp(vbuf, "hk") == 0 ||
        std::strcmp(vbuf, "hant") == 0) {
        return OverlayLanguage::ZhHant;
    }
    if (std::strcmp(vbuf, "ja") == 0 || std::strcmp(vbuf, "jp") == 0 ||
        std::strcmp(vbuf, "ja_jp") == 0 || std::strcmp(vbuf, "ja-jp") == 0 ||
        std::strcmp(vbuf, "japanese") == 0) {
        return OverlayLanguage::Ja;
    }
    if (std::strcmp(vbuf, "en") == 0 || std::strcmp(vbuf, "en_us") == 0 ||
        std::strcmp(vbuf, "en-us") == 0 || std::strcmp(vbuf, "english") == 0 ||
        std::strcmp(vbuf, "0") == 0 || std::strcmp(vbuf, "false") == 0 ||
        std::strcmp(vbuf, "off") == 0) {
        return OverlayLanguage::En;
    }
    return OverlayLanguage::ZhHans;
}

inline OverlayLanguage stepOverlayLanguage(OverlayLanguage current, int dir) {
    const int idx = (static_cast<int>(current) + dir + 4) % 4;
    return static_cast<OverlayLanguage>(idx);
}

inline OverlayLanguage effectiveOverlayLanguage(const SwitchSettings& cfg) {
    if (!cfg.overlayChinese && cfg.overlayLanguage == OverlayLanguage::ZhHans) {
        return OverlayLanguage::En;
    }
    return cfg.overlayLanguage;
}

inline void setOverlayLanguage(SwitchSettings& cfg, OverlayLanguage lang) {
    cfg.overlayLanguage = lang;
    cfg.overlayChinese = (lang == OverlayLanguage::ZhHans ||
                          lang == OverlayLanguage::ZhHant);
}

inline const char* switchBindButtonDisplayName(SwitchBindButton btn,
                                               OverlayLanguage lang) {
    switch (btn) {
        case SwitchBindButton::ZR: return "ZR";
        case SwitchBindButton::ZL: return "ZL";
        case SwitchBindButton::R: return "R";
        case SwitchBindButton::L: return "L";
        case SwitchBindButton::SR: return "SR";
        case SwitchBindButton::SL: return "SL";
        case SwitchBindButton::A: return "A";
        case SwitchBindButton::B: return "B";
        case SwitchBindButton::X: return "X";
        case SwitchBindButton::Y: return "Y";
        case SwitchBindButton::DpadUp:
            switch (lang) {
                case OverlayLanguage::ZhHans: return "\xE6\x96\xB9\xE5\x90\x91\xE4\xB8\x8A";
                case OverlayLanguage::ZhHant: return "\xE6\x96\xB9\xE5\x90\x91\xE4\xB8\x8A";
                case OverlayLanguage::Ja: return "\xE5\x8D\x81\xE5\xAD\x97\xE4\xB8\x8A";
                case OverlayLanguage::En:
                default: return "D-UP";
            }
        case SwitchBindButton::DpadDown:
            switch (lang) {
                case OverlayLanguage::ZhHans: return "\xE6\x96\xB9\xE5\x90\x91\xE4\xB8\x8B";
                case OverlayLanguage::ZhHant: return "\xE6\x96\xB9\xE5\x90\x91\xE4\xB8\x8B";
                case OverlayLanguage::Ja: return "\xE5\x8D\x81\xE5\xAD\x97\xE4\xB8\x8B";
                case OverlayLanguage::En:
                default: return "D-DOWN";
            }
        case SwitchBindButton::DpadLeft:
            switch (lang) {
                case OverlayLanguage::ZhHans: return "\xE6\x96\xB9\xE5\x90\x91\xE5\xB7\xA6";
                case OverlayLanguage::ZhHant: return "\xE6\x96\xB9\xE5\x90\x91\xE5\xB7\xA6";
                case OverlayLanguage::Ja: return "\xE5\x8D\x81\xE5\xAD\x97\xE5\xB7\xA6";
                case OverlayLanguage::En:
                default: return "D-LEFT";
            }
        case SwitchBindButton::DpadRight:
            switch (lang) {
                case OverlayLanguage::ZhHans: return "\xE6\x96\xB9\xE5\x90\x91\xE5\x8F\xB3";
                case OverlayLanguage::ZhHant: return "\xE6\x96\xB9\xE5\x90\x91\xE5\x8F\xB3";
                case OverlayLanguage::Ja: return "\xE5\x8D\x81\xE5\xAD\x97\xE5\x8F\xB3";
                case OverlayLanguage::En:
                default: return "D-RIGHT";
            }
        case SwitchBindButton::L3: return "L3";
        case SwitchBindButton::R3: return "R3";
        case SwitchBindButton::Plus: return "+";
        case SwitchBindButton::Minus: return "-";
        case SwitchBindButton::None:
        default:
            switch (lang) {
                case OverlayLanguage::ZhHans: return "\xE6\x9C\xAA\xE7\xBB\x91\xE5\xAE\x9A";
                case OverlayLanguage::ZhHant: return "\xE6\x9C\xAA\xE7\xB6\x81\xE5\xAE\x9A";
                case OverlayLanguage::Ja: return "\xE6\x9C\xAA\xE8\xA8\xAD\xE5\xAE\x9A";
                case OverlayLanguage::En:
                default: return "NONE";
            }
    }
}

inline const char* switchBindButtonDisplayName(SwitchBindButton btn,
                                               bool zh = false) {
    return switchBindButtonDisplayName(
        btn, zh ? OverlayLanguage::ZhHans : OverlayLanguage::En);
}

inline SwitchBindButton parseSwitchBindButton(const char* vbuf,
                                              SwitchBindButton fallback) {
    if (vbuf == nullptr || vbuf[0] == '\0') return fallback;
    if (std::strcmp(vbuf, "none") == 0 || std::strcmp(vbuf, "off") == 0)
        return SwitchBindButton::None;
    if (std::strcmp(vbuf, "zr") == 0 || std::strcmp(vbuf, "r2") == 0)
        return SwitchBindButton::ZR;
    if (std::strcmp(vbuf, "zl") == 0 || std::strcmp(vbuf, "l2") == 0)
        return SwitchBindButton::ZL;
    if (std::strcmp(vbuf, "r") == 0 || std::strcmp(vbuf, "r1") == 0)
        return SwitchBindButton::R;
    if (std::strcmp(vbuf, "l") == 0 || std::strcmp(vbuf, "l1") == 0)
        return SwitchBindButton::L;
    if (std::strcmp(vbuf, "sr") == 0) return SwitchBindButton::SR;
    if (std::strcmp(vbuf, "sl") == 0) return SwitchBindButton::SL;
    if (std::strcmp(vbuf, "a") == 0) return SwitchBindButton::A;
    if (std::strcmp(vbuf, "b") == 0) return SwitchBindButton::B;
    if (std::strcmp(vbuf, "x") == 0) return SwitchBindButton::X;
    if (std::strcmp(vbuf, "y") == 0) return SwitchBindButton::Y;
    if (std::strcmp(vbuf, "up") == 0 || std::strcmp(vbuf, "dpad_up") == 0)
        return SwitchBindButton::DpadUp;
    if (std::strcmp(vbuf, "down") == 0 || std::strcmp(vbuf, "dpad_down") == 0)
        return SwitchBindButton::DpadDown;
    if (std::strcmp(vbuf, "left") == 0 || std::strcmp(vbuf, "dpad_left") == 0)
        return SwitchBindButton::DpadLeft;
    if (std::strcmp(vbuf, "right") == 0 || std::strcmp(vbuf, "dpad_right") == 0)
        return SwitchBindButton::DpadRight;
    if (std::strcmp(vbuf, "l3") == 0 || std::strcmp(vbuf, "stick_l") == 0)
        return SwitchBindButton::L3;
    if (std::strcmp(vbuf, "r3") == 0 || std::strcmp(vbuf, "stick_r") == 0)
        return SwitchBindButton::R3;
    if (std::strcmp(vbuf, "plus") == 0 || std::strcmp(vbuf, "start") == 0 ||
        std::strcmp(vbuf, "+") == 0)
        return SwitchBindButton::Plus;
    if (std::strcmp(vbuf, "minus") == 0 || std::strcmp(vbuf, "select") == 0 ||
        std::strcmp(vbuf, "-") == 0)
        return SwitchBindButton::Minus;
    return fallback;
}

inline int normalizeRewardMultiplier(int raw) {
    static constexpr int kAllowed[7] = {1, 2, 5, 10, 20, 50, 100};
    if (raw <= 1) return 1;
    if (raw >= 100) return 100;
    int best = kAllowed[0];
    int bestDist = raw - best;
    if (bestDist < 0) bestDist = -bestDist;
    for (int i = 1; i < 7; ++i) {
        int d = raw - kAllowed[i];
        if (d < 0) d = -d;
        if (d < bestDist) {
            bestDist = d;
            best = kAllowed[i];
        }
    }
    return best;
}

inline int stepRewardMultiplier(int current, int dir) {
    static constexpr int kAllowed[7] = {1, 2, 5, 10, 20, 50, 100};
    const int norm = normalizeRewardMultiplier(current);
    int idx = 0;
    for (int i = 0; i < 7; ++i) {
        if (kAllowed[i] == norm) {
            idx = i;
            break;
        }
    }
    idx = (idx + dir + 7) % 7;
    return kAllowed[idx];
}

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
        case CasSharpenLevel::High: return 0.68f;
        case CasSharpenLevel::Low:
        default: return 0.34f;
    }
}

inline const char* smokeLevelName(SmokeLevel lvl) {
    switch (lvl) {
        case SmokeLevel::Original: return "original";
        case SmokeLevel::Thick: return "thick";
        case SmokeLevel::DriftMax: return "max";
        case SmokeLevel::Enhanced:
        default: return "enhanced";
    }
}

inline const char* smokeLevelDisplayName(SmokeLevel lvl) {
    switch (lvl) {
        case SmokeLevel::Original: return "STOCK";
        case SmokeLevel::Thick: return "THICK";
        case SmokeLevel::DriftMax: return "DRIFT MAX";
        case SmokeLevel::Enhanced:
        default: return "ENHANCED";
    }
}

inline SmokeLevel parseSmokeLevel(const char* vbuf) {
    if (vbuf == nullptr) {
        return SmokeLevel::Enhanced;
    }
    if (std::strcmp(vbuf, "original") == 0 || std::strcmp(vbuf, "stock") == 0 ||
        std::strcmp(vbuf, "default") == 0 || std::strcmp(vbuf, "off") == 0 ||
        std::strcmp(vbuf, "0") == 0) {
        return SmokeLevel::Original;
    }
    if (std::strcmp(vbuf, "thick") == 0 || std::strcmp(vbuf, "high") == 0 ||
        std::strcmp(vbuf, "heavy") == 0 || std::strcmp(vbuf, "2") == 0) {
        return SmokeLevel::Thick;
    }
    if (std::strcmp(vbuf, "max") == 0 || std::strcmp(vbuf, "drift") == 0 ||
        std::strcmp(vbuf, "drift_max") == 0 || std::strcmp(vbuf, "driftmax") == 0 ||
        std::strcmp(vbuf, "ultra") == 0 || std::strcmp(vbuf, "3") == 0) {
        return SmokeLevel::DriftMax;
    }
    return SmokeLevel::Enhanced;
}

inline const char* nextLookStyleName(NextLookStyle s) {
    switch (s) {
        case NextLookStyle::Off: return "off";
        case NextLookStyle::Cinema: return "cinema";
        case NextLookStyle::Vivid: return "vivid";
        case NextLookStyle::Next:
        default: return "next";
    }
}

inline const char* nextLookStyleDisplayName(NextLookStyle s) {
    switch (s) {
        case NextLookStyle::Off: return "STOCK";
        case NextLookStyle::Cinema: return "CINEMA";
        case NextLookStyle::Vivid: return "VIVID";
        case NextLookStyle::Next:
        default: return "NEXT REALISM";
    }
}

inline NextLookStyle parseNextLookStyle(const char* vbuf) {
    if (vbuf == nullptr) return NextLookStyle::Next;
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "stock") == 0 ||
        std::strcmp(vbuf, "original") == 0 || std::strcmp(vbuf, "0") == 0) {
        return NextLookStyle::Off;
    }
    if (std::strcmp(vbuf, "cinema") == 0 || std::strcmp(vbuf, "film") == 0 ||
        std::strcmp(vbuf, "2") == 0) {
        return NextLookStyle::Cinema;
    }
    if (std::strcmp(vbuf, "vivid") == 0 || std::strcmp(vbuf, "vibrant") == 0 ||
        std::strcmp(vbuf, "3") == 0) {
        return NextLookStyle::Vivid;
    }
    return NextLookStyle::Next;
}

inline const char* acesToneMapName(AcesToneMapLevel lvl) {
    switch (lvl) {
        case AcesToneMapLevel::Off: return "off";
        case AcesToneMapLevel::Strong: return "strong";
        case AcesToneMapLevel::Standard:
        default: return "standard";
    }
}

inline const char* acesToneMapDisplayName(AcesToneMapLevel lvl) {
    switch (lvl) {
        case AcesToneMapLevel::Off: return "OFF";
        case AcesToneMapLevel::Strong: return "STRONG (ACES)";
        case AcesToneMapLevel::Standard:
        default: return "STANDARD (ACES)";
    }
}

inline float acesToneMapStrength(AcesToneMapLevel lvl) {
    switch (lvl) {
        case AcesToneMapLevel::Off: return 0.0f;
        case AcesToneMapLevel::Strong: return 0.90f;
        case AcesToneMapLevel::Standard:
        default: return 0.55f;
    }
}

inline AcesToneMapLevel parseAcesToneMap(const char* vbuf) {
    if (vbuf == nullptr) return AcesToneMapLevel::Standard;
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "0") == 0 ||
        std::strcmp(vbuf, "none") == 0 || std::strcmp(vbuf, "false") == 0) {
        return AcesToneMapLevel::Off;
    }
    if (std::strcmp(vbuf, "strong") == 0 || std::strcmp(vbuf, "high") == 0 ||
        std::strcmp(vbuf, "full") == 0 || std::strcmp(vbuf, "2") == 0) {
        return AcesToneMapLevel::Strong;
    }
    return AcesToneMapLevel::Standard;
}

inline const char* bloomLevelName(BloomLevel lvl) {
    switch (lvl) {
        case BloomLevel::Off: return "off";
        case BloomLevel::Soft: return "soft";
        case BloomLevel::Strong: return "strong";
        case BloomLevel::Cinema:
        default: return "cinema";
    }
}

inline const char* bloomLevelDisplayName(BloomLevel lvl) {
    switch (lvl) {
        case BloomLevel::Off: return "OFF";
        case BloomLevel::Soft: return "SOFT";
        case BloomLevel::Strong: return "STRONG";
        case BloomLevel::Cinema:
        default: return "CINEMA";
    }
}

inline float bloomIntensity(BloomLevel lvl) {
    switch (lvl) {
        case BloomLevel::Off: return 0.0f;
        case BloomLevel::Soft: return 0.22f;
        case BloomLevel::Strong: return 0.56f;
        case BloomLevel::Cinema:
        default: return 0.36f;
    }
}

inline float bloomThreshold(BloomLevel lvl) {
    switch (lvl) {
        case BloomLevel::Soft: return 0.88f;
        case BloomLevel::Strong: return 0.76f;
        case BloomLevel::Cinema:
        default: return 0.84f;
    }
}

inline BloomLevel parseBloomLevel(const char* vbuf) {
    if (vbuf == nullptr) return BloomLevel::Cinema;
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "0") == 0 ||
        std::strcmp(vbuf, "none") == 0) {
        return BloomLevel::Off;
    }
    if (std::strcmp(vbuf, "soft") == 0 || std::strcmp(vbuf, "low") == 0 ||
        std::strcmp(vbuf, "1") == 0) {
        return BloomLevel::Soft;
    }
    if (std::strcmp(vbuf, "strong") == 0 || std::strcmp(vbuf, "high") == 0 ||
        std::strcmp(vbuf, "max") == 0 || std::strcmp(vbuf, "3") == 0) {
        return BloomLevel::Strong;
    }
    return BloomLevel::Cinema;
}

inline const char* clearcoatLevelName(ClearcoatLevel lvl) {
    switch (lvl) {
        case ClearcoatLevel::Off: return "off";
        case ClearcoatLevel::Mirror: return "mirror";
        case ClearcoatLevel::Enhanced:
        default: return "enhanced";
    }
}

inline const char* clearcoatLevelDisplayName(ClearcoatLevel lvl) {
    switch (lvl) {
        case ClearcoatLevel::Off: return "STOCK";
        case ClearcoatLevel::Mirror: return "MIRROR GLAZE";
        case ClearcoatLevel::Enhanced:
        default: return "CLEARCOAT";
    }
}

inline float clearcoatStrength(ClearcoatLevel lvl) {
    switch (lvl) {
        case ClearcoatLevel::Off: return 0.0f;
        case ClearcoatLevel::Mirror: return 1.00f;
        case ClearcoatLevel::Enhanced:
        default: return 0.60f;
    }
}

inline ClearcoatLevel parseClearcoatLevel(const char* vbuf) {
    if (vbuf == nullptr) return ClearcoatLevel::Enhanced;
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "stock") == 0 ||
        std::strcmp(vbuf, "original") == 0 || std::strcmp(vbuf, "0") == 0) {
        return ClearcoatLevel::Off;
    }
    if (std::strcmp(vbuf, "mirror") == 0 || std::strcmp(vbuf, "max") == 0 ||
        std::strcmp(vbuf, "high") == 0 || std::strcmp(vbuf, "glaze") == 0 ||
        std::strcmp(vbuf, "2") == 0) {
        return ClearcoatLevel::Mirror;
    }
    return ClearcoatLevel::Enhanced;
}

inline const char* trackSurfaceName(TrackSurfaceMode mode) {
    switch (mode) {
        case TrackSurfaceMode::Dry: return "dry";
        case TrackSurfaceMode::Wet: return "wet";
        case TrackSurfaceMode::Damp:
        default: return "damp";
    }
}

inline const char* trackSurfaceDisplayName(TrackSurfaceMode mode) {
    switch (mode) {
        case TrackSurfaceMode::Dry: return "DRY REALISTIC";
        case TrackSurfaceMode::Wet: return "WET MIRROR";
        case TrackSurfaceMode::Damp:
        default: return "DAMP SHEEN";
    }
}

inline float trackWetnessStrength(TrackSurfaceMode mode) {
    switch (mode) {
        case TrackSurfaceMode::Dry: return 0.0f;
        case TrackSurfaceMode::Wet: return 1.00f;
        case TrackSurfaceMode::Damp:
        default: return 0.42f;
    }
}

inline TrackSurfaceMode parseTrackSurfaceMode(const char* vbuf) {
    if (vbuf == nullptr) return TrackSurfaceMode::Damp;
    if (std::strcmp(vbuf, "dry") == 0 || std::strcmp(vbuf, "off") == 0 ||
        std::strcmp(vbuf, "stock") == 0 || std::strcmp(vbuf, "0") == 0) {
        return TrackSurfaceMode::Dry;
    }
    if (std::strcmp(vbuf, "wet") == 0 || std::strcmp(vbuf, "rain") == 0 ||
        std::strcmp(vbuf, "mirror") == 0 || std::strcmp(vbuf, "2") == 0) {
        return TrackSurfaceMode::Wet;
    }
    return TrackSurfaceMode::Damp;
}

inline const char* fakeGiLevelName(FakeGiLevel lvl) {
    switch (lvl) {
        case FakeGiLevel::Off: return "off";
        case FakeGiLevel::Sky: return "sky";
        case FakeGiLevel::Natural:
        default: return "natural";
    }
}

inline const char* fakeGiLevelDisplayName(FakeGiLevel lvl) {
    switch (lvl) {
        case FakeGiLevel::Off: return "OFF";
        case FakeGiLevel::Sky: return "SKY BOUNCE";
        case FakeGiLevel::Natural:
        default: return "NATURAL";
    }
}

inline float fakeGiStrength(FakeGiLevel lvl) {
    switch (lvl) {
        case FakeGiLevel::Off: return 0.0f;
        case FakeGiLevel::Sky: return 1.00f;
        case FakeGiLevel::Natural:
        default: return 0.55f;
    }
}

inline FakeGiLevel parseFakeGiLevel(const char* vbuf) {
    if (vbuf == nullptr) return FakeGiLevel::Natural;
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "0") == 0 ||
        std::strcmp(vbuf, "none") == 0) {
        return FakeGiLevel::Off;
    }
    if (std::strcmp(vbuf, "sky") == 0 || std::strcmp(vbuf, "high") == 0 ||
        std::strcmp(vbuf, "strong") == 0 || std::strcmp(vbuf, "2") == 0) {
        return FakeGiLevel::Sky;
    }
    return FakeGiLevel::Natural;
}

inline const char* metalPbrLevelName(MetalPbrLevel lvl) {
    switch (lvl) {
        case MetalPbrLevel::Off: return "off";
        case MetalPbrLevel::Chrome: return "chrome";
        case MetalPbrLevel::Realism:
        default: return "realism";
    }
}

inline const char* metalPbrLevelDisplayName(MetalPbrLevel lvl) {
    switch (lvl) {
        case MetalPbrLevel::Off: return "OFF";
        case MetalPbrLevel::Chrome: return "BRUSHED CHROME";
        case MetalPbrLevel::Realism:
        default: return "STEEL PBR";
    }
}

inline float metalPbrStrength(MetalPbrLevel lvl) {
    switch (lvl) {
        case MetalPbrLevel::Off: return 0.0f;
        case MetalPbrLevel::Chrome: return 1.00f;
        case MetalPbrLevel::Realism:
        default: return 0.68f;
    }
}

inline MetalPbrLevel parseMetalPbrLevel(const char* vbuf) {
    if (vbuf == nullptr) return MetalPbrLevel::Realism;
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "0") == 0 ||
        std::strcmp(vbuf, "none") == 0 || std::strcmp(vbuf, "stock") == 0) {
        return MetalPbrLevel::Off;
    }
    if (std::strcmp(vbuf, "chrome") == 0 || std::strcmp(vbuf, "high") == 0 ||
        std::strcmp(vbuf, "strong") == 0 || std::strcmp(vbuf, "max") == 0 ||
        std::strcmp(vbuf, "2") == 0) {
        return MetalPbrLevel::Chrome;
    }
    return MetalPbrLevel::Realism;
}

inline const char* ssaoLevelName(SsaoLevel lvl) {
    switch (lvl) {
        case SsaoLevel::Off: return "off";
        case SsaoLevel::Strong: return "strong";
        case SsaoLevel::Standard:
        default: return "standard";
    }
}

inline const char* ssaoLevelDisplayName(SsaoLevel lvl) {
    switch (lvl) {
        case SsaoLevel::Off: return "OFF";
        case SsaoLevel::Strong: return "STRONG (AO)";
        case SsaoLevel::Standard:
        default: return "STANDARD (AO)";
    }
}

inline float ssaoStrength(SsaoLevel lvl) {
    switch (lvl) {
        case SsaoLevel::Off: return 0.0f;
        case SsaoLevel::Strong: return 1.00f;
        case SsaoLevel::Standard:
        default: return 0.78f;
    }
}

inline SsaoLevel parseSsaoLevel(const char* vbuf) {
    if (vbuf == nullptr) return SsaoLevel::Standard;
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "0") == 0 ||
        std::strcmp(vbuf, "none") == 0 || std::strcmp(vbuf, "false") == 0) {
        return SsaoLevel::Off;
    }
    if (std::strcmp(vbuf, "strong") == 0 || std::strcmp(vbuf, "high") == 0 ||
        std::strcmp(vbuf, "max") == 0 || std::strcmp(vbuf, "2") == 0) {
        return SsaoLevel::Strong;
    }
    return SsaoLevel::Standard;
}

inline const char* ssrModeName(SsrMode mode) {
    switch (mode) {
        case SsrMode::Off: return "off";
        case SsrMode::Always: return "always";
        case SsrMode::WetOnly:
        default: return "wet";
    }
}

inline const char* ssrModeDisplayName(SsrMode mode) {
    switch (mode) {
        case SsrMode::Off: return "OFF";
        case SsrMode::Always: return "ALWAYS (SSR)";
        case SsrMode::WetOnly:
        default: return "WET ONLY";
    }
}

inline float ssrStrengthForSettings(const SwitchSettings& cfg) {
    switch (cfg.ssrMode) {
        case SsrMode::Off: return 0.0f;
        case SsrMode::Always:
            return (cfg.trackSurface == TrackSurfaceMode::Wet) ? 0.90f : 0.42f;
        case SsrMode::WetOnly:
        default:
            return (cfg.trackSurface == TrackSurfaceMode::Wet) ? 0.85f : 0.0f;
    }
}

inline SsrMode parseSsrMode(const char* vbuf) {
    if (vbuf == nullptr) return SsrMode::WetOnly;
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "0") == 0 ||
        std::strcmp(vbuf, "none") == 0 || std::strcmp(vbuf, "false") == 0) {
        return SsrMode::Off;
    }
    if (std::strcmp(vbuf, "always") == 0 || std::strcmp(vbuf, "on") == 0 ||
        std::strcmp(vbuf, "high") == 0 || std::strcmp(vbuf, "2") == 0) {
        return SsrMode::Always;
    }
    return SsrMode::WetOnly;
}

inline const char* chaseCamStyleName(ChaseCamStyle s) {
    switch (s) {
        case ChaseCamStyle::Nfs19Dynamic: return "nfs19";
        case ChaseCamStyle::Nfs19LowWide: return "nfs19_low";
        case ChaseCamStyle::Stock:
        default: return "stock";
    }
}

inline ChaseCamStyle parseChaseCamStyle(const char* vbuf) {
    if (vbuf == nullptr) return ChaseCamStyle::Stock;
    if (std::strcmp(vbuf, "nfs19_low") == 0 || std::strcmp(vbuf, "nfs19_lowwide") == 0 ||
        std::strcmp(vbuf, "low") == 0 ||
        std::strcmp(vbuf, "wide") == 0 || std::strcmp(vbuf, "2") == 0) {
        return ChaseCamStyle::Nfs19LowWide;
    }
    if (std::strcmp(vbuf, "nfs19") == 0 || std::strcmp(vbuf, "nfs2015") == 0 ||
        std::strcmp(vbuf, "dynamic") == 0 || std::strcmp(vbuf, "1") == 0) {
        return ChaseCamStyle::Nfs19Dynamic;
    }
    return ChaseCamStyle::Stock;
}

inline const char* driftPhysicsModeName(DriftPhysicsMode m) {
    switch (m) {
        case DriftPhysicsMode::StreetDrift: return "street";
        case DriftPhysicsMode::ProDrift: return "pro";
        case DriftPhysicsMode::RallyLoose: return "rally";
        case DriftPhysicsMode::Stock:
        default: return "stock";
    }
}

inline const char* wiperModeName(WiperMode m) {
    switch (m) {
        case WiperMode::Fast: return "fast";
        case WiperMode::Off: return "off";
        case WiperMode::Auto:
        default: return "auto";
    }
}

inline WiperMode parseWiperMode(const char* vbuf) {
    if (vbuf == nullptr) return WiperMode::Auto;
    if (std::strcmp(vbuf, "fast") == 0 || std::strcmp(vbuf, "high") == 0 ||
        std::strcmp(vbuf, "max") == 0 || std::strcmp(vbuf, "1") == 0) {
        return WiperMode::Fast;
    }
    if (std::strcmp(vbuf, "off") == 0 || std::strcmp(vbuf, "none") == 0 ||
        std::strcmp(vbuf, "disabled") == 0 || std::strcmp(vbuf, "2") == 0) {
        return WiperMode::Off;
    }
    return WiperMode::Auto;
}

inline const char* weatherModeName(WeatherMode m) {
    switch (m) {
        case WeatherMode::Clear: return "clear";
        case WeatherMode::Sunset: return "sunset";
        case WeatherMode::Windy: return "windy";
        case WeatherMode::Rain: return "rain";
        case WeatherMode::Thunderstorm: return "storm";
        case WeatherMode::Cycle: return "cycle";
        case WeatherMode::Auto:
        default: return "auto";
    }
}

inline WeatherMode parseWeatherMode(const char* vbuf) {
    if (vbuf == nullptr) return WeatherMode::Auto;
    if (std::strcmp(vbuf, "clear") == 0 || std::strcmp(vbuf, "sunny") == 0 || std::strcmp(vbuf, "1") == 0) return WeatherMode::Clear;
    if (std::strcmp(vbuf, "sunset") == 0 || std::strcmp(vbuf, "dusk") == 0 || std::strcmp(vbuf, "evening") == 0 || std::strcmp(vbuf, "2") == 0) return WeatherMode::Sunset;
    if (std::strcmp(vbuf, "windy") == 0 || std::strcmp(vbuf, "wind") == 0 || std::strcmp(vbuf, "overcast") == 0 || std::strcmp(vbuf, "3") == 0) return WeatherMode::Windy;
    if (std::strcmp(vbuf, "rain") == 0 || std::strcmp(vbuf, "wet") == 0 || std::strcmp(vbuf, "4") == 0) return WeatherMode::Rain;
    if (std::strcmp(vbuf, "storm") == 0 || std::strcmp(vbuf, "thunder") == 0 || std::strcmp(vbuf, "thunderstorm") == 0 || std::strcmp(vbuf, "5") == 0) return WeatherMode::Thunderstorm;
    if (std::strcmp(vbuf, "cycle") == 0 || std::strcmp(vbuf, "dynamic") == 0 || std::strcmp(vbuf, "6") == 0) return WeatherMode::Cycle;
    return WeatherMode::Auto;
}

inline DriftPhysicsMode parseDriftPhysicsMode(const char* vbuf) {
    if (vbuf == nullptr) return DriftPhysicsMode::Stock;
    if (std::strcmp(vbuf, "rally") == 0 || std::strcmp(vbuf, "rally_loose") == 0 ||
        std::strcmp(vbuf, "loose") == 0 || std::strcmp(vbuf, "gravel") == 0 ||
        std::strcmp(vbuf, "3") == 0) {
        return DriftPhysicsMode::RallyLoose;
    }
    if (std::strcmp(vbuf, "pro") == 0 || std::strcmp(vbuf, "pro_drift") == 0 ||
        std::strcmp(vbuf, "max") == 0 || std::strcmp(vbuf, "2") == 0) {
        return DriftPhysicsMode::ProDrift;
    }
    if (std::strcmp(vbuf, "street") == 0 || std::strcmp(vbuf, "street_drift") == 0 ||
        std::strcmp(vbuf, "sport") == 0 || std::strcmp(vbuf, "sport_slide") == 0 ||
        std::strcmp(vbuf, "drift") == 0 || std::strcmp(vbuf, "on") == 0 ||
        std::strcmp(vbuf, "1") == 0) {
        return DriftPhysicsMode::StreetDrift;
    }
    return DriftPhysicsMode::Stock;
}

inline const char* customRaceModeKey(int m) {
    switch (m) {
        case 1: return "tt1";
        case 2: return "cup";
        case 3: return "elimination";
        case 4: return "h2h";
        case 5: return "endurance";
        case 6: return "speed_record";
        case 7: return "autocross";
        case 8: return "speed_snap";
        case 9: return "hunter";
        case 10: return "sandbox";
        case 0:
        default: return "hotlap";
    }
}

inline int parseCustomRaceModeKey(const char* vbuf) {
    if (vbuf == nullptr) return 0;
    if (std::strcmp(vbuf, "tt1") == 0 || std::strcmp(vbuf, "1lap") == 0 || std::strcmp(vbuf, "1") == 0) return 1;
    if (std::strcmp(vbuf, "cup") == 0 || std::strcmp(vbuf, "race") == 0 || std::strcmp(vbuf, "2") == 0) return 2;
    if (std::strcmp(vbuf, "elimination") == 0 || std::strcmp(vbuf, "elim") == 0 || std::strcmp(vbuf, "3") == 0) return 3;
    if (std::strcmp(vbuf, "h2h") == 0 || std::strcmp(vbuf, "head2head") == 0 || std::strcmp(vbuf, "4") == 0) return 4;
    if (std::strcmp(vbuf, "endurance") == 0 || std::strcmp(vbuf, "endur") == 0 || std::strcmp(vbuf, "5") == 0) return 5;
    if (std::strcmp(vbuf, "speed_record") == 0 || std::strcmp(vbuf, "spdrec") == 0 || std::strcmp(vbuf, "6") == 0) return 6;
    if (std::strcmp(vbuf, "autocross") == 0 || std::strcmp(vbuf, "autox") == 0 || std::strcmp(vbuf, "7") == 0) return 7;
    if (std::strcmp(vbuf, "speed_snap") == 0 || std::strcmp(vbuf, "spdsnap") == 0 || std::strcmp(vbuf, "8") == 0) return 8;
    if (std::strcmp(vbuf, "hunter") == 0 || std::strcmp(vbuf, "9") == 0) return 9;
    if (std::strcmp(vbuf, "sandbox") == 0 || std::strcmp(vbuf, "free") == 0 || std::strcmp(vbuf, "10") == 0) return 10;
    return 0;
}

inline const char* customOpponentPresetKey(int p) {
    switch (p) {
        case 1: return "same_car";
        case 2: return "gt3";
        case 3: return "hypercar";
        case 4: return "custom";
        case 0:
        default: return "auto";
    }
}

inline int parseCustomOpponentPresetKey(const char* vbuf) {
    if (vbuf == nullptr) return 0;
    if (std::strcmp(vbuf, "same_car") == 0 || std::strcmp(vbuf, "onemake") == 0 || std::strcmp(vbuf, "1") == 0) return 1;
    if (std::strcmp(vbuf, "gt3") == 0 || std::strcmp(vbuf, "supercar") == 0 || std::strcmp(vbuf, "2") == 0) return 2;
    if (std::strcmp(vbuf, "hypercar") == 0 || std::strcmp(vbuf, "lmp") == 0 || std::strcmp(vbuf, "3") == 0) return 3;
    if (std::strcmp(vbuf, "custom") == 0 || std::strcmp(vbuf, "ids") == 0 || std::strcmp(vbuf, "4") == 0) return 4;
    return 0;
}

inline void applyNextVisualsPreset(SwitchSettings& cfg) {
    cfg.nextStyle = NextLookStyle::Next;
    cfg.acesToneMap = AcesToneMapLevel::Standard;
    cfg.bloomLevel = BloomLevel::Cinema;
    cfg.clearcoatLevel = ClearcoatLevel::Enhanced;
    cfg.trackSurface = TrackSurfaceMode::Damp;
    cfg.fakeGiLevel = FakeGiLevel::Natural;
    cfg.metalPbrLevel = MetalPbrLevel::Realism;
    cfg.ssaoLevel = SsaoLevel::Standard;
    cfg.ssrMode = SsrMode::WetOnly;
    cfg.fxaaEnabled = true;
    cfg.casSharpen = CasSharpenLevel::Low;
    cfg.smokeLevel = SmokeLevel::Enhanced;
}

inline void applyNextWetShowcasePreset(SwitchSettings& cfg) {
    cfg.nextStyle = NextLookStyle::Cinema;
    cfg.acesToneMap = AcesToneMapLevel::Strong;
    cfg.bloomLevel = BloomLevel::Strong;
    cfg.clearcoatLevel = ClearcoatLevel::Mirror;
    cfg.trackSurface = TrackSurfaceMode::Wet;
    cfg.fakeGiLevel = FakeGiLevel::Sky;
    cfg.metalPbrLevel = MetalPbrLevel::Chrome;
    cfg.ssaoLevel = SsaoLevel::Strong;
    cfg.ssrMode = SsrMode::Always;
    cfg.fxaaEnabled = true;
    cfg.casSharpen = CasSharpenLevel::Low;
    cfg.smokeLevel = SmokeLevel::Thick;
}

inline void resetNfsCamTuning(SwitchSettings& cfg) {
    cfg.nfsCamDistPct = 100;
    cfg.nfsCamHeightPct = 100;
    cfg.nfsCamFovOffset = 0;
    cfg.nfsCamDriftSwingPct = 100;
    cfg.nfsCamRollPct = 100;
}

inline void resetCockpitCamTuning(SwitchSettings& cfg) {
    cfg.cockpitSeatForeCm = 0;
    cfg.cockpitSeatHeightCm = 0;
    cfg.cockpitFovOffset = 0;
    cfg.cockpitLookApexPct = 0;
    cfg.wiperMode = WiperMode::Auto;
}

inline void resetAllCamTuning(SwitchSettings& cfg) {
    resetNfsCamTuning(cfg);
    resetCockpitCamTuning(cfg);
}

inline void applyHandheldSmoothVisualsPreset(SwitchSettings& cfg) {
    cfg.nextStyle = NextLookStyle::Next;
    cfg.acesToneMap = AcesToneMapLevel::Standard;
    cfg.bloomLevel = BloomLevel::Off;
    cfg.clearcoatLevel = ClearcoatLevel::Enhanced;
    cfg.trackSurface = TrackSurfaceMode::Damp;
    cfg.fakeGiLevel = FakeGiLevel::Natural;
    cfg.metalPbrLevel = MetalPbrLevel::Realism;
    cfg.ssaoLevel = SsaoLevel::Off;
    cfg.ssrMode = SsrMode::Off;
    cfg.fxaaEnabled = false;
    cfg.casSharpen = CasSharpenLevel::Low;
    cfg.smokeLevel = SmokeLevel::Original;
}

inline void applyStockVisualsPreset(SwitchSettings& cfg) {
    cfg.nextStyle = NextLookStyle::Off;
    cfg.acesToneMap = AcesToneMapLevel::Off;
    cfg.bloomLevel = BloomLevel::Off;
    cfg.clearcoatLevel = ClearcoatLevel::Off;
    cfg.trackSurface = TrackSurfaceMode::Dry;
    cfg.fakeGiLevel = FakeGiLevel::Off;
    cfg.metalPbrLevel = MetalPbrLevel::Off;
    cfg.ssaoLevel = SsaoLevel::Off;
    cfg.ssrMode = SsrMode::Off;
    cfg.fxaaEnabled = false;
    cfg.casSharpen = CasSharpenLevel::Off;
    cfg.smokeLevel = SmokeLevel::Original;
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
    char vbuf[128]{};
    char rawVal[128]{};
    size_t vlen = 0;
    while (val[vlen] != '\0' && val[vlen] != '#' && val[vlen] != ';' &&
           !std::isspace(static_cast<unsigned char>(val[vlen])) &&
           vlen + 1 < sizeof(vbuf)) {
        rawVal[vlen] = val[vlen];
        vbuf[vlen] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(val[vlen])));
        ++vlen;
    }
    rawVal[vlen] = '\0';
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
    } else if (std::strcmp(key, "smoke_effect") == 0 ||
               std::strcmp(key, "smoke_level") == 0 ||
               std::strcmp(key, "smoke") == 0) {
        cfg.smokeLevel = parseSmokeLevel(vbuf);
    } else if (std::strcmp(key, "next_style") == 0 ||
               std::strcmp(key, "color_grade") == 0 ||
               std::strcmp(key, "next_look") == 0) {
        cfg.nextStyle = parseNextLookStyle(vbuf);
    } else if (std::strcmp(key, "aces_tonemap") == 0 ||
               std::strcmp(key, "aces") == 0 ||
               std::strcmp(key, "tonemap") == 0) {
        cfg.acesToneMap = parseAcesToneMap(vbuf);
    } else if (std::strcmp(key, "hdr_bloom") == 0 ||
               std::strcmp(key, "bloom") == 0) {
        cfg.bloomLevel = parseBloomLevel(vbuf);
    } else if (std::strcmp(key, "clearcoat_rt") == 0 ||
               std::strcmp(key, "clearcoat") == 0 ||
               std::strcmp(key, "car_clearcoat") == 0) {
        cfg.clearcoatLevel = parseClearcoatLevel(vbuf);
    } else if (std::strcmp(key, "track_surface") == 0 ||
               std::strcmp(key, "wet_track") == 0 ||
               std::strcmp(key, "road_reflect") == 0) {
        cfg.trackSurface = parseTrackSurfaceMode(vbuf);
    } else if (std::strcmp(key, "fake_gi") == 0 ||
               std::strcmp(key, "sky_gi") == 0 ||
               std::strcmp(key, "gi_bounce") == 0) {
        cfg.fakeGiLevel = parseFakeGiLevel(vbuf);
    } else if (std::strcmp(key, "metal_pbr") == 0 ||
               std::strcmp(key, "metal_materials") == 0 ||
               std::strcmp(key, "pbr_metal") == 0) {
        cfg.metalPbrLevel = parseMetalPbrLevel(vbuf);
    } else if (std::strcmp(key, "ssao_contact") == 0 ||
               std::strcmp(key, "ssao") == 0 ||
               std::strcmp(key, "contact_ao") == 0) {
        cfg.ssaoLevel = parseSsaoLevel(vbuf);
    } else if (std::strcmp(key, "ssr_reflect") == 0 ||
               std::strcmp(key, "ssr") == 0 ||
               std::strcmp(key, "screen_reflect") == 0) {
        cfg.ssrMode = parseSsrMode(vbuf);
    } else if (std::strcmp(key, "fxaa_aa") == 0 ||
               std::strcmp(key, "fxaa") == 0) {
        cfg.fxaaEnabled = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "overlay_lang") == 0 ||
               std::strcmp(key, "menu_lang") == 0 ||
               std::strcmp(key, "lang") == 0) {
        setOverlayLanguage(cfg, parseOverlayLanguage(vbuf));
    } else if (std::strcmp(key, "reward_multiplier") == 0 ||
               std::strcmp(key, "reward_mult") == 0) {
        const int parsed = std::atoi(vbuf);
        if (parsed >= 1) {
            cfg.rewardMultiplier = normalizeRewardMultiplier(parsed);
        }
    } else if (std::strcmp(key, "unlock_all") == 0 ||
               std::strcmp(key, "unlock_all_content") == 0 ||
               std::strcmp(key, "rra_unlock_all") == 0) {
        cfg.unlockAllContent = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "manual_transmission") == 0 ||
               std::strcmp(key, "manual_shift") == 0) {
        cfg.manualTransmission = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "right_stick_pedal") == 0 ||
               std::strcmp(key, "rstick_pedal") == 0) {
        cfg.rightStickPedal = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "joycon_wheel") == 0 ||
               std::strcmp(key, "wheel_mode") == 0) {
        cfg.joyconWheelMode = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "steer_deadzone") == 0) {
        cfg.steerDeadzonePct = clampInt(std::atoi(vbuf), 0, 25);
    } else if (std::strcmp(key, "steer_curve") == 0) {
        const int parsed = std::atoi(vbuf);
        if (parsed >= 100) {
            cfg.steerCurvePct = clampInt(parsed, 100, 200);
        }
    } else if (std::strcmp(key, "key_throttle") == 0) {
        cfg.keyThrottle = parseSwitchBindButton(vbuf, cfg.keyThrottle);
    } else if (std::strcmp(key, "key_brake") == 0) {
        cfg.keyBrake = parseSwitchBindButton(vbuf, cfg.keyBrake);
    } else if (std::strcmp(key, "key_upshift") == 0) {
        cfg.keyUpshift = parseSwitchBindButton(vbuf, cfg.keyUpshift);
    } else if (std::strcmp(key, "key_downshift") == 0) {
        cfg.keyDownshift = parseSwitchBindButton(vbuf, cfg.keyDownshift);
    } else if (std::strcmp(key, "key_camera") == 0) {
        cfg.keyCamera = parseSwitchBindButton(vbuf, cfg.keyCamera);
    } else if (std::strcmp(key, "key_rear_view") == 0) {
        cfg.keyRearView = parseSwitchBindButton(vbuf, cfg.keyRearView);
    } else if (std::strcmp(key, "key_pause") == 0) {
        cfg.keyPause = parseSwitchBindButton(vbuf, cfg.keyPause);
    } else if (std::strcmp(key, "video_capture") == 0 ||
               std::strcmp(key, "screen_record") == 0) {
        cfg.videoCaptureEnabled = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "record_duration") == 0 ||
               std::strcmp(key, "record_seconds") == 0) {
        cfg.recordDurationSec = normalizeRecordDurationSec(std::atoi(vbuf));
    } else if (std::strcmp(key, "active_car_mod") == 0 ||
               std::strcmp(key, "car_mod") == 0) {
        if (std::strcmp(vbuf, "none") == 0 || std::strcmp(vbuf, "stock") == 0) {
            cfg.activeCarMod[0] = '\0';
        } else {
            std::snprintf(cfg.activeCarMod, sizeof(cfg.activeCarMod), "%s", rawVal);
        }
    } else if (std::strcmp(key, "active_track_mod") == 0 ||
               std::strcmp(key, "track_mod") == 0) {
        if (std::strcmp(vbuf, "none") == 0 || std::strcmp(vbuf, "stock") == 0) {
            cfg.activeTrackMod[0] = '\0';
        } else {
            std::snprintf(cfg.activeTrackMod, sizeof(cfg.activeTrackMod), "%s", rawVal);
        }
    } else if (std::strcmp(key, "timetrial_hud") == 0 ||
               std::strcmp(key, "tt_hud") == 0) {
        cfg.timeTrialHudEnabled = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "timetrial_continuous") == 0 ||
               std::strcmp(key, "tt_continuous") == 0) {
        cfg.timeTrialContinuous = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "timetrial_auto_mod_car") == 0 ||
               std::strcmp(key, "tt_auto_mod_car") == 0) {
        cfg.timeTrialAutoModCar = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "timetrial_track_id") == 0 ||
               std::strcmp(key, "tt_track_id") == 0) {
        const int parsed = std::atoi(vbuf);
        if (parsed >= 0 && parsed < 10000) {
            cfg.timeTrialTrackId = parsed;
        }
    } else if (std::strcmp(key, "custom_race_mode") == 0 ||
               std::strcmp(key, "race_mode") == 0) {
        cfg.customRaceMode = parseCustomRaceModeKey(vbuf);
        if (cfg.customRaceMode == 1) {
            cfg.timeTrialContinuous = false;
        } else if (cfg.customRaceMode == 0) {
            cfg.timeTrialContinuous = true;
        }
    } else if (std::strcmp(key, "custom_race_laps") == 0 ||
               std::strcmp(key, "race_laps") == 0) {
        cfg.customRaceLaps = clampInt(std::atoi(vbuf), 1, 99);
    } else if (std::strcmp(key, "custom_race_opponents") == 0 ||
               std::strcmp(key, "race_opponents") == 0) {
        cfg.customRaceOpponents = clampInt(std::atoi(vbuf), 0, 21);
    } else if (std::strcmp(key, "custom_race_grid_pos") == 0 ||
               std::strcmp(key, "race_grid_pos") == 0) {
        cfg.customRaceGridPos = clampInt(std::atoi(vbuf), 0, 22);
    } else if (std::strcmp(key, "custom_race_drafting") == 0 ||
               std::strcmp(key, "drafting") == 0 ||
               std::strcmp(key, "slipstream") == 0) {
        cfg.customRaceDrafting = parseSwitchBool(vbuf);
    } else if (std::strcmp(key, "custom_race_opp_preset") == 0 ||
               std::strcmp(key, "opponent_preset") == 0) {
        cfg.customRaceOpponentPreset = parseCustomOpponentPresetKey(vbuf);
    } else if (std::strcmp(key, "custom_opponents") == 0 ||
               std::strcmp(key, "custom_race_opp_ids") == 0) {
        size_t outI = 0;
        for (size_t i = 0; val[i] != '\0' && val[i] != '#' && val[i] != ';' &&
                           val[i] != '\r' && val[i] != '\n' &&
                           outI + 1 < sizeof(cfg.customRaceOpponentIds); ++i) {
            const char c = val[i];
            if ((c >= '0' && c <= '9') || c == ',' || c == ' ') {
                cfg.customRaceOpponentIds[outI++] = c;
            }
        }
        cfg.customRaceOpponentIds[outI] = '\0';
    } else if (std::strcmp(key, "chase_cam") == 0 ||
               std::strcmp(key, "chase_cam_style") == 0 ||
               std::strcmp(key, "nfs19_cam") == 0) {
        cfg.chaseCamStyle = parseChaseCamStyle(vbuf);
    } else if (std::strcmp(key, "nfs_cam_dist") == 0) {
        cfg.nfsCamDistPct = clampInt(std::atoi(vbuf), 65, 140);
    } else if (std::strcmp(key, "nfs_cam_height") == 0) {
        cfg.nfsCamHeightPct = clampInt(std::atoi(vbuf), 65, 140);
    } else if (std::strcmp(key, "nfs_cam_fov") == 0) {
        cfg.nfsCamFovOffset = clampInt(std::atoi(vbuf), -12, 18);
    } else if (std::strcmp(key, "nfs_cam_swing") == 0) {
        cfg.nfsCamDriftSwingPct = clampInt(std::atoi(vbuf), 0, 150);
    } else if (std::strcmp(key, "nfs_cam_roll") == 0) {
        cfg.nfsCamRollPct = clampInt(std::atoi(vbuf), 0, 150);
    } else if (std::strcmp(key, "drift_physics") == 0 ||
               std::strcmp(key, "drift_mode") == 0) {
        cfg.driftPhysicsMode = parseDriftPhysicsMode(vbuf);
    } else if (std::strcmp(key, "weather_mode") == 0 ||
               std::strcmp(key, "weather") == 0) {
        cfg.weatherMode = parseWeatherMode(vbuf);
    } else if (std::strcmp(key, "cockpit_seat_fore") == 0 ||
               std::strcmp(key, "seat_fore") == 0) {
        cfg.cockpitSeatForeCm = clampInt(std::atoi(vbuf), -8, 14);
    } else if (std::strcmp(key, "cockpit_seat_height") == 0 ||
               std::strcmp(key, "seat_height") == 0) {
        cfg.cockpitSeatHeightCm = clampInt(std::atoi(vbuf), -10, 4);
    } else if (std::strcmp(key, "cockpit_fov") == 0 ||
               std::strcmp(key, "cockpit_fov_offset") == 0) {
        cfg.cockpitFovOffset = clampInt(std::atoi(vbuf), -15, 20);
    } else if (std::strcmp(key, "cockpit_look_apex") == 0 ||
               std::strcmp(key, "look_apex") == 0) {
        cfg.cockpitLookApexPct = clampInt(std::atoi(vbuf), 0, 150);
    } else if (std::strcmp(key, "wiper_mode") == 0 ||
               std::strcmp(key, "wipers") == 0) {
        cfg.wiperMode = parseWiperMode(vbuf);
    }
}

inline size_t formatSwitchConfig(const SwitchSettings& cfg, char* buf,
                                 size_t bufSize) {
    if (buf == nullptr || bufSize == 0) return 0;
    const int n = std::snprintf(
        buf, bufSize,
        "# RR3 Switch Config (L+R+Minus)\n"
        "resolution=%s\n"
        "rumble=%s\n"
        "gyro=%s\n"
        "gyro_sensitivity=%d\n"
        "gyro_deadzone=%d\n"
        "gyro_invert=%d\n"
        "graphics=%s\n"
        "cas_sharpen=%s\n"
        "smoke_effect=%s\n"
        "next_style=%s\n"
        "aces_tonemap=%s\n"
        "hdr_bloom=%s\n"
        "clearcoat_rt=%s\n"
        "track_surface=%s\n"
        "fake_gi=%s\n"
        "metal_pbr=%s\n"
        "ssao_contact=%s\n"
        "ssr_reflect=%s\n"
        "fxaa_aa=%s\n"
        "player_name=%s\n"
        "overlay_lang=%s\n"
        "reward_multiplier=%d\n"
        "unlock_all=%d\n"
        "manual_transmission=%d\n"
        "right_stick_pedal=%d\n"
        "joycon_wheel=%d\n"
        "steer_deadzone=%d\n"
        "steer_curve=%d\n"
        "key_throttle=%s\n"
        "key_brake=%s\n"
        "key_upshift=%s\n"
        "key_downshift=%s\n"
        "key_camera=%s\n"
        "key_rear_view=%s\n"
        "key_pause=%s\n"
        "video_capture=%d\n"
        "record_duration=%d\n",
        resolutionModeName(cfg.resolutionMode),
        rumbleLevelName(cfg.rumbleLevel),
        cfg.gyroEnabled ? "on" : "off",
        clampInt(cfg.gyroSensitivityPct, 40, 200),
        clampInt(cfg.gyroDeadzonePct, 0, 20),
        cfg.gyroInvert ? 1 : 0,
        graphicsPresetName(cfg.graphicsPreset),
        casSharpenName(cfg.casSharpen),
        smokeLevelName(cfg.smokeLevel),
        nextLookStyleName(cfg.nextStyle),
        acesToneMapName(cfg.acesToneMap),
        bloomLevelName(cfg.bloomLevel),
        clearcoatLevelName(cfg.clearcoatLevel),
        trackSurfaceName(cfg.trackSurface),
        fakeGiLevelName(cfg.fakeGiLevel),
        metalPbrLevelName(cfg.metalPbrLevel),
        ssaoLevelName(cfg.ssaoLevel),
        ssrModeName(cfg.ssrMode),
        cfg.fxaaEnabled ? "on" : "off",
        cfg.playerName,
        overlayLanguageName(effectiveOverlayLanguage(cfg)),
        normalizeRewardMultiplier(cfg.rewardMultiplier),
        cfg.unlockAllContent ? 1 : 0,
        cfg.manualTransmission ? 1 : 0,
        cfg.rightStickPedal ? 1 : 0,
        cfg.joyconWheelMode ? 1 : 0,
        clampInt(cfg.steerDeadzonePct, 0, 25),
        clampInt(cfg.steerCurvePct, 100, 200),
        switchBindButtonName(cfg.keyThrottle),
        switchBindButtonName(cfg.keyBrake),
        switchBindButtonName(cfg.keyUpshift),
        switchBindButtonName(cfg.keyDownshift),
        switchBindButtonName(cfg.keyCamera),
        switchBindButtonName(cfg.keyRearView),
        switchBindButtonName(cfg.keyPause),
        cfg.videoCaptureEnabled ? 1 : 0,
        normalizeRecordDurationSec(cfg.recordDurationSec));
    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    size_t pos = static_cast<size_t>(n) >= bufSize ? bufSize - 1u
                                                   : static_cast<size_t>(n);
    auto appendLine = [&](const char* fmt, auto val) {
        if (pos + 2 >= bufSize) return;
        const int a = std::snprintf(buf + pos, bufSize - pos, fmt, val);
        if (a > 0) {
            pos = (pos + static_cast<size_t>(a) >= bufSize)
                      ? (bufSize - 1u)
                      : (pos + static_cast<size_t>(a));
        }
    };
    if (cfg.activeCarMod[0] != '\0') appendLine("active_car_mod=%s\n", cfg.activeCarMod);
    if (cfg.activeTrackMod[0] != '\0') appendLine("active_track_mod=%s\n", cfg.activeTrackMod);
    if (!cfg.timeTrialHudEnabled) appendLine("timetrial_hud=%d\n", 0);
    if (!cfg.timeTrialContinuous) appendLine("timetrial_continuous=%d\n", 0);
    if (!cfg.timeTrialAutoModCar) appendLine("timetrial_auto_mod_car=%d\n", 0);
    if (cfg.timeTrialTrackId != 22) appendLine("timetrial_track_id=%d\n", cfg.timeTrialTrackId);
    if (cfg.customRaceMode != 0) {
        appendLine("custom_race_mode=%s\n", customRaceModeKey(cfg.customRaceMode));
    }
    if (cfg.customRaceLaps != 3) appendLine("custom_race_laps=%d\n", clampInt(cfg.customRaceLaps, 1, 99));
    if (cfg.customRaceOpponents != 15) appendLine("custom_race_opponents=%d\n", clampInt(cfg.customRaceOpponents, 0, 21));
    if (cfg.customRaceGridPos != 8) appendLine("custom_race_grid_pos=%d\n", clampInt(cfg.customRaceGridPos, 0, 22));
    if (cfg.customRaceDrafting) appendLine("custom_race_drafting=%d\n", 1);
    if (cfg.customRaceOpponentPreset != 0) {
        appendLine("custom_race_opp_preset=%s\n", customOpponentPresetKey(cfg.customRaceOpponentPreset));
    }
    if (cfg.customRaceOpponentIds[0] != '\0' &&
        std::strcmp(cfg.customRaceOpponentIds, "609,155,156,6,2") != 0) {
        appendLine("custom_opponents=%s\n", cfg.customRaceOpponentIds);
    }
    if (cfg.chaseCamStyle != ChaseCamStyle::Stock) {
        appendLine("chase_cam=%s\n", chaseCamStyleName(cfg.chaseCamStyle));
    }
    if (cfg.nfsCamDistPct != 100) appendLine("nfs_cam_dist=%d\n", clampInt(cfg.nfsCamDistPct, 65, 140));
    if (cfg.nfsCamHeightPct != 100) appendLine("nfs_cam_height=%d\n", clampInt(cfg.nfsCamHeightPct, 65, 140));
    if (cfg.nfsCamFovOffset != 0) appendLine("nfs_cam_fov=%d\n", clampInt(cfg.nfsCamFovOffset, -12, 18));
    if (cfg.nfsCamDriftSwingPct != 100) appendLine("nfs_cam_swing=%d\n", clampInt(cfg.nfsCamDriftSwingPct, 0, 150));
    if (cfg.nfsCamRollPct != 100) appendLine("nfs_cam_roll=%d\n", clampInt(cfg.nfsCamRollPct, 0, 150));
    if (cfg.driftPhysicsMode != DriftPhysicsMode::Stock) {
        appendLine("drift_physics=%s\n", driftPhysicsModeName(cfg.driftPhysicsMode));
    }
    if (cfg.weatherMode != WeatherMode::Auto) {
        appendLine("weather_mode=%s\n", weatherModeName(cfg.weatherMode));
    }
    if (cfg.cockpitSeatForeCm != 0) {
        appendLine("cockpit_seat_fore=%d\n", clampInt(cfg.cockpitSeatForeCm, -8, 14));
    }
    if (cfg.cockpitSeatHeightCm != 0) {
        appendLine("cockpit_seat_height=%d\n", clampInt(cfg.cockpitSeatHeightCm, -10, 4));
    }
    if (cfg.cockpitFovOffset != 0) {
        appendLine("cockpit_fov=%d\n", clampInt(cfg.cockpitFovOffset, -15, 20));
    }
    if (cfg.cockpitLookApexPct != 0) {
        appendLine("cockpit_look_apex=%d\n", clampInt(cfg.cockpitLookApexPct, 0, 150));
    }
    if (cfg.wiperMode != WiperMode::Auto) {
        appendLine("wiper_mode=%s\n", wiperModeName(cfg.wiperMode));
    }
    return pos;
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

// Rotates Switch IMU readings into canonical steering-wheel coordinates:
//   +X = right edge of wheel, +Y = top of wheel, +Z = out toward driver.
inline GyroSteerInput mapGyroForOrientation(float rawAx, float rawAy,
                                            float rawAz, float rawGz,
                                            JoyConWheelOrientation orient) {
    GyroSteerInput out{};
    switch (orient) {
        case JoyConWheelOrientation::HorizontalLeft:
            // Left Joy-Con rotated 90 deg CW in official Nintendo Joy-Con Wheel
            // (SL/SR rail on top, stick on left).
            out.accelX = -rawAy;
            out.accelY = rawAx;
            out.accelZ = rawAz;
            out.gyroZ = rawGz;
            break;
        case JoyConWheelOrientation::HorizontalRight:
            // Right Joy-Con rotated 90 deg CCW in official Nintendo Joy-Con Wheel
            // (SL/SR rail on top, A/B/X/Y on right).
            out.accelX = rawAy;
            out.accelY = -rawAx;
            out.accelZ = rawAz;
            out.gyroZ = rawGz;
            break;
        case JoyConWheelOrientation::Upright:
        default:
            out.accelX = rawAx;
            out.accelY = rawAy;
            out.accelZ = rawAz;
            out.gyroZ = rawGz;
            break;
    }
    return out;
}

// Smooth rescaled deadzone + power-law linearity curve for steering stick/wheel.
inline float computeShapedAxis(float raw, int deadzonePct, int curvePct) {
    const float clamped = clampFloat(raw, -1.0f, 1.0f);
    const float dz = static_cast<float>(clampInt(deadzonePct, 0, 25)) / 100.0f;
    const float mag = std::fabs(clamped);
    if (mag <= dz) {
        return 0.0f;
    }
    const float u = clampFloat((mag - dz) / (1.0f - dz), 0.0f, 1.0f);
    const float gamma = static_cast<float>(clampInt(curvePct, 100, 200)) / 100.0f;
    const float curved = (gamma <= 1.001f) ? u : std::pow(u, gamma);
    return (clamped < 0.0f) ? -curved : curved;
}

// Right-stick Y linear pedal conversion:
//   ryUp in [-1..+1] where +1.0 = full UP (throttle) and -1.0 = full DOWN (brake).
inline void computeRightStickPedals(float ryUp, int deadzonePct,
                                    float* outThrottle, float* outBrake) {
    const float dz = static_cast<float>(clampInt(deadzonePct, 4, 25)) / 100.0f;
    float throttle = 0.0f;
    float brake = 0.0f;
    if (ryUp > dz) {
        throttle = clampFloat((ryUp - dz) / (1.0f - dz), 0.0f, 1.0f);
    } else if (ryUp < -dz) {
        brake = clampFloat((-ryUp - dz) / (1.0f - dz), 0.0f, 1.0f);
    }
    if (outThrottle != nullptr) *outThrottle = throttle;
    if (outBrake != nullptr) *outBrake = brake;
}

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
void switchPlatformSetDeferredSave(bool defer);
void switchPlatformFlushDeferredSave();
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
void resetSwitchGyroNeutral();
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
