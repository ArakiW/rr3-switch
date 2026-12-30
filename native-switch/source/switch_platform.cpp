#include "rr3/switch_platform.hpp"
#include "rr3/switch_recorder.hpp"

#include "rr3/elf_preflight.hpp"
#include "rr3/fmod_audout.hpp"
#include "rr3/gfx_backend.hpp"
#include "rr3/jni_bridge.hpp"
#include "rr3/mod_manager.hpp"
#include "rr3/next_shaders.hpp"
#include "rr3/player_name_patch.hpp"
#include "rr3/recovery_guard.hpp"

#include <switch.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace rr3 {
namespace {

constexpr const char* kSwitchConfigPath =
    "sdmc:/switch/rr3-native-rehost/rr3-switch.conf";
constexpr const char* kSwitchLogPath =
    "sdmc:/switch/rr3-native-rehost.guest-view.log";

platform::SwitchSettings g_settings{};
bool g_initialized = false;
AppletHookCookie g_appletHookCookie{};
bool g_hookInstalled = false;

std::atomic<bool> g_isDocked{false};
std::atomic<bool> g_isSuspended{false};
std::atomic<bool> g_exitRequested{false};
std::atomic<bool> g_pendingPauseGuest{false};
std::atomic<bool> g_pendingResumeGuest{false};
std::atomic<bool> g_vibResyncNeeded{true};
std::atomic<bool> g_sixAxisResyncNeeded{true};
std::atomic<bool> g_gyroNeutralResetRequested{true};
std::atomic<bool> g_guestAccelRequested{false};
bool g_guestPausedByHost = false;

// HD Rumble state
HidVibrationDeviceHandle g_vibHandles[2]{};
s32 g_vibHandleCount = 0;
HidNpadIdType g_vibNpadId = HidNpadIdType_No1;
HidNpadStyleTag g_vibStyle = static_cast<HidNpadStyleTag>(0);
bool g_vibZeroSent = true;
float g_impactDecay = 0.0f;
unsigned g_testPulseFrames = 0;
float g_testPulseStrength = 0.0f;

// SixAxis sensor state
HidSixAxisSensorHandle g_sixAxisHandles[2]{};
s32 g_sixAxisHandleCount = 0;
HidNpadIdType g_sixAxisNpadId = HidNpadIdType_No1;
HidNpadStyleTag g_sixAxisStyle = static_cast<HidNpadStyleTag>(0);
bool g_sixAxisRunning = false;

// Software keyboard request queue (populated from JNI, serviced at frame top)
bool g_deferSettingsSave = false;
bool g_settingsSavePending = false;
Mutex g_kbdMutex = 0;
struct KeyboardRequest {
    bool pending{false};
    bool active{false};
    uint64_t callbackPtr{0};
    int maxLength{0};
    bool uppercaseOnly{false};
    bool alphaNumericOnly{false};
    bool isPassword{false};
    char initialText[256]{};
};
KeyboardRequest g_kbdReq{};

void loadSettingsFromDisk() {
    g_settings = platform::SwitchSettings{};
    std::FILE* fp = std::fopen(kSwitchConfigPath, "rb");
    if (fp == nullptr) {
        return;
    }
    char line[256];
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        platform::parseSwitchConfigLine(line, g_settings);
    }
    std::fclose(fp);
}

void saveSettingsToDisk() {
    char buf[4096];
    const size_t len =
        platform::formatSwitchConfig(g_settings, buf, sizeof(buf));
    if (len == 0) {
        return;
    }
    std::FILE* fp = std::fopen(kSwitchConfigPath, "wb");
    if (fp == nullptr) {
        return;
    }
    std::fwrite(buf, 1, len, fp);
    std::fclose(fp);
}

void applyJoyConHoldType(bool wheelMode) {
    if (wheelMode) {
        hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);
        hidSetNpadJoyAssignmentModeSingleByDefault(HidNpadIdType_No1);
    } else {
        hidSetNpadJoyHoldType(HidNpadJoyHoldType_Vertical);
        hidSetNpadJoyAssignmentModeDual(HidNpadIdType_No1);
    }
    g_sixAxisResyncNeeded.store(true, std::memory_order_release);
    g_vibResyncNeeded.store(true, std::memory_order_release);
}

HidNpadStyleTag primaryStyleFromSet(u32 styleSet, bool isHandheld) {
    if (isHandheld && (styleSet & HidNpadStyleTag_NpadHandheld) != 0) {
        return HidNpadStyleTag_NpadHandheld;
    }
    if ((styleSet & HidNpadStyleTag_NpadFullKey) != 0) {
        return HidNpadStyleTag_NpadFullKey;
    }
    if ((styleSet & HidNpadStyleTag_NpadJoyDual) != 0) {
        return HidNpadStyleTag_NpadJoyDual;
    }
    if ((styleSet & HidNpadStyleTag_NpadHandheld) != 0) {
        return HidNpadStyleTag_NpadHandheld;
    }
    if ((styleSet & HidNpadStyleTag_NpadJoyLeft) != 0) {
        return HidNpadStyleTag_NpadJoyLeft;
    }
    if ((styleSet & HidNpadStyleTag_NpadJoyRight) != 0) {
        return HidNpadStyleTag_NpadJoyRight;
    }
    if ((styleSet & HidNpadStyleTag_NpadGc) != 0) {
        return HidNpadStyleTag_NpadGc;
    }
    return static_cast<HidNpadStyleTag>(0);
}

bool styleSupportsTwoVibrationHandles(HidNpadStyleTag style) {
    return style == HidNpadStyleTag_NpadFullKey ||
           style == HidNpadStyleTag_NpadHandheld ||
           style == HidNpadStyleTag_NpadJoyDual;
}

bool styleSupportsSixAxis(HidNpadStyleTag style) {
    return style == HidNpadStyleTag_NpadFullKey ||
           style == HidNpadStyleTag_NpadHandheld ||
           style == HidNpadStyleTag_NpadJoyDual ||
           style == HidNpadStyleTag_NpadJoyLeft ||
           style == HidNpadStyleTag_NpadJoyRight;
}

void sendZeroVibrationNow() {
    if (g_vibHandleCount <= 0) {
        g_vibZeroSent = true;
        return;
    }
    HidVibrationValue zero[2]{};
    zero[0].freq_low = 160.0f;
    zero[0].freq_high = 320.0f;
    zero[1] = zero[0];
    hidSendVibrationValues(g_vibHandles, zero, g_vibHandleCount);
    g_vibZeroSent = true;
}

void ensureVibrationDevices(const PadState* pad) {
    if (pad == nullptr) {
        return;
    }
    const bool isHandheld = padIsHandheld(pad);
    const HidNpadIdType targetId =
        isHandheld ? HidNpadIdType_Handheld : HidNpadIdType_No1;
    const HidNpadStyleTag targetStyle =
        primaryStyleFromSet(padGetStyleSet(pad), isHandheld);

    if (targetStyle == static_cast<HidNpadStyleTag>(0)) {
        if (g_vibHandleCount > 0) {
            sendZeroVibrationNow();
            g_vibHandleCount = 0;
            g_vibStyle = static_cast<HidNpadStyleTag>(0);
        }
        return;
    }

    const bool resync = g_vibResyncNeeded.exchange(false, std::memory_order_acq_rel);
    if (!resync && g_vibHandleCount > 0 && g_vibNpadId == targetId &&
        g_vibStyle == targetStyle) {
        return;
    }

    if (g_vibHandleCount > 0) {
        sendZeroVibrationNow();
    }
    g_vibHandleCount = 0;
    const s32 wanted = styleSupportsTwoVibrationHandles(targetStyle) ? 2 : 1;
    const Result rc =
        hidInitializeVibrationDevices(g_vibHandles, wanted, targetId, targetStyle);
    if (R_SUCCEEDED(rc)) {
        g_vibHandleCount = wanted;
        g_vibNpadId = targetId;
        g_vibStyle = targetStyle;
        g_vibZeroSent = true;
    } else if (wanted == 2) {
        const Result rc1 =
            hidInitializeVibrationDevices(g_vibHandles, 1, targetId, targetStyle);
        if (R_SUCCEEDED(rc1)) {
            g_vibHandleCount = 1;
            g_vibNpadId = targetId;
            g_vibStyle = targetStyle;
            g_vibZeroSent = true;
        }
    }
}

void stopSixAxisSensors() {
    if (g_sixAxisRunning) {
        for (s32 i = 0; i < g_sixAxisHandleCount; ++i) {
            hidStopSixAxisSensor(g_sixAxisHandles[i]);
        }
    }
    g_sixAxisRunning = false;
    g_sixAxisHandleCount = 0;
    g_sixAxisStyle = static_cast<HidNpadStyleTag>(0);
}

void ensureSixAxisSensors(const PadState* pad) {
    if (pad == nullptr) {
        return;
    }
    const bool isHandheld = padIsHandheld(pad);
    const HidNpadIdType targetId =
        isHandheld ? HidNpadIdType_Handheld : HidNpadIdType_No1;
    const HidNpadStyleTag targetStyle =
        primaryStyleFromSet(padGetStyleSet(pad), isHandheld);

    if (!styleSupportsSixAxis(targetStyle)) {
        stopSixAxisSensors();
        return;
    }

    const bool resync =
        g_sixAxisResyncNeeded.exchange(false, std::memory_order_acq_rel);
    if (!resync && g_sixAxisRunning && g_sixAxisHandleCount > 0 &&
        g_sixAxisNpadId == targetId && g_sixAxisStyle == targetStyle) {
        return;
    }

    stopSixAxisSensors();
    const s32 wanted = (targetStyle == HidNpadStyleTag_NpadJoyDual) ? 2 : 1;
    const Result rc = hidGetSixAxisSensorHandles(g_sixAxisHandles, wanted,
                                                 targetId, targetStyle);
    if (R_SUCCEEDED(rc)) {
        bool anyStarted = false;
        for (s32 i = 0; i < wanted; ++i) {
            if (R_SUCCEEDED(hidStartSixAxisSensor(g_sixAxisHandles[i]))) {
                anyStarted = true;
            }
        }
        if (anyStarted) {
            g_sixAxisHandleCount = wanted;
            g_sixAxisNpadId = targetId;
            g_sixAxisStyle = targetStyle;
            g_sixAxisRunning = true;
        }
    }
}

void onAppletHookCallback(AppletHookType hook, void* /*param*/) {
    switch (hook) {
        case AppletHookType_OnFocusState: {
            const AppletFocusState focus = appletGetFocusState();
            if (focus != AppletFocusState_InFocus) {
                if (!g_isSuspended.exchange(true, std::memory_order_acq_rel)) {
                    audout::setSuspended(true);
                    sendZeroVibrationNow();
                    switchPlatformFlushDeferredSave();
                    g_pendingResumeGuest.store(false, std::memory_order_release);
                    g_pendingPauseGuest.store(true, std::memory_order_release);
                }
            } else {
                if (g_isSuspended.exchange(false, std::memory_order_acq_rel)) {
                    audout::setSuspended(false);
                    g_vibResyncNeeded.store(true, std::memory_order_release);
                    g_sixAxisResyncNeeded.store(true, std::memory_order_release);
                    g_pendingPauseGuest.store(false, std::memory_order_release);
                    g_pendingResumeGuest.store(true, std::memory_order_release);
                }
            }
            break;
        }
        case AppletHookType_OnResume: {
            g_isSuspended.store(false, std::memory_order_release);
            audout::setSuspended(false);
            g_vibResyncNeeded.store(true, std::memory_order_release);
            g_sixAxisResyncNeeded.store(true, std::memory_order_release);
            g_pendingPauseGuest.store(false, std::memory_order_release);
            g_pendingResumeGuest.store(true, std::memory_order_release);
            break;
        }
        case AppletHookType_OnOperationMode: {
            const bool docked =
                (appletGetOperationMode() == AppletOperationMode_Console);
            g_isDocked.store(docked, std::memory_order_release);
            g_vibResyncNeeded.store(true, std::memory_order_release);
            g_sixAxisResyncNeeded.store(true, std::memory_order_release);
            appendGuestBootLine(kSwitchLogPath, "switch-op-mode", 0,
                                docked ? 1ULL : 0ULL,
                                docked ? "mode=docked" : "mode=handheld");
            break;
        }
        case AppletHookType_OnExitRequest: {
            g_exitRequested.store(true, std::memory_order_release);
            sendZeroVibrationNow();
            switchPlatformFlushDeferredSave();
            break;
        }
        default:
            break;
    }
}

Result runModalSwkbd(const char* headerText, const char* subText,
                     const char* initialText, int maxLength,
                     int minLength, bool isPassword,
                     char* outBuf, size_t outBufSize) {
    if (outBuf == nullptr || outBufSize == 0) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }
    std::snprintf(outBuf, outBufSize, "%s",
                  initialText != nullptr ? initialText : "");

    sendZeroVibrationNow();
    audout::setSuspended(true);

    SwkbdConfig kbd{};
    Result rc = swkbdCreate(&kbd, 0);
    if (R_SUCCEEDED(rc)) {
        if (isPassword) {
            swkbdConfigMakePresetPassword(&kbd);
        } else {
            swkbdConfigMakePresetDefault(&kbd);
        }
        swkbdConfigSetHeaderText(
            &kbd, (headerText != nullptr && headerText[0] != '\0')
                      ? headerText
                      : "Real Racing 3");
        if (subText != nullptr && subText[0] != '\0') {
            swkbdConfigSetSubText(&kbd, subText);
        }
        swkbdConfigSetOkButtonText(&kbd, "OK");
        if (initialText != nullptr && initialText[0] != '\0') {
            swkbdConfigSetInitialText(&kbd, initialText);
        }
        if (minLength >= 0) {
            swkbdConfigSetStringLenMin(&kbd, static_cast<u32>(minLength));
        }
        const u32 maxLen =
            (maxLength > 0 && maxLength < 250)
                ? static_cast<u32>(maxLength)
                : 64u;
        swkbdConfigSetStringLenMax(&kbd, maxLen);
        rc = swkbdShow(&kbd, outBuf, outBufSize);
        swkbdClose(&kbd);
    }

    audout::setSuspended(g_isSuspended.load(std::memory_order_acquire));
    return rc;
}

}  // namespace

void initSwitchPlatform() {
    if (g_initialized) {
        return;
    }
    g_initialized = true;
    loadSettingsFromDisk();
    modManagerInit();
    next_shaders::syncLiveParamsFromSettings(g_settings);
    setCustomPlayerName(g_settings.playerName);
    hidEnableUsbFullKeyController(true);
    if (g_settings.joyconWheelMode) {
        applyJoyConHoldType(true);
    }

    const bool docked =
        (appletGetOperationMode() == AppletOperationMode_Console);
    g_isDocked.store(docked, std::memory_order_release);
    g_isSuspended.store(appletGetFocusState() != AppletFocusState_InFocus,
                        std::memory_order_release);
    g_exitRequested.store(false, std::memory_order_release);
    g_pendingPauseGuest.store(false, std::memory_order_release);
    g_pendingResumeGuest.store(false, std::memory_order_release);
    g_vibResyncNeeded.store(true, std::memory_order_release);
    g_sixAxisResyncNeeded.store(true, std::memory_order_release);

    if (!g_hookInstalled) {
        appletHook(&g_appletHookCookie, onAppletHookCallback, nullptr);
        g_hookInstalled = true;
    }

    initSwitchRecording(g_settings.videoCaptureEnabled);

    int targetW = 1280;
    int targetH = 720;
    resolveSwitchStartupSurfaceSize(&targetW, &targetH);
    char diag[288];
    std::snprintf(
        diag, sizeof(diag),
        "op=%s res=%s target=%dx%d rumble=%s gyro=%s sens=%d smoke=%s "
        "next=%s aces=%s bloom=%s cc=%s road=%s gi=%s metal=%s",
        docked ? "docked" : "handheld",
        platform::resolutionModeName(g_settings.resolutionMode),
        targetW, targetH,
        platform::rumbleLevelName(g_settings.rumbleLevel),
        g_settings.gyroEnabled ? "on" : "off",
        g_settings.gyroSensitivityPct,
        platform::smokeLevelName(g_settings.smokeLevel),
        platform::nextLookStyleName(g_settings.nextStyle),
        platform::acesToneMapName(g_settings.acesToneMap),
        platform::bloomLevelName(g_settings.bloomLevel),
        platform::clearcoatLevelName(g_settings.clearcoatLevel),
        platform::trackSurfaceName(g_settings.trackSurface),
        platform::fakeGiLevelName(g_settings.fakeGiLevel),
        platform::metalPbrLevelName(g_settings.metalPbrLevel));
    appendGuestBootLine(kSwitchLogPath, "switch-platform-init", 0, 0, diag);
}

void shutdownSwitchPlatform() {
    switchPlatformSetDeferredSave(false);
    switchPlatformFlushDeferredSave();
    shutdownSwitchRecording();
    sendZeroVibrationNow();
    stopSixAxisSensors();
    if (g_settings.joyconWheelMode) {
        applyJoyConHoldType(false);
    }
    audout::setSuspended(false);
    if (g_hookInstalled) {
        appletUnhook(&g_appletHookCookie);
        g_hookInstalled = false;
    }
    g_initialized = false;
}

const platform::SwitchSettings& switchPlatformSettings() {
    if (!g_initialized) {
        initSwitchPlatform();
    }
    return g_settings;
}

void updateSwitchPlatformSettings(const platform::SwitchSettings& settings,
                                  bool saveToDisk) {
    const bool prevWheelMode = g_settings.joyconWheelMode;
    const bool prevVideoCap = g_settings.videoCaptureEnabled;
    g_settings = settings;
    platform::sanitizePlayerName(settings.playerName, g_settings.playerName,
                                 sizeof(g_settings.playerName));
    setCustomPlayerName(g_settings.playerName);
    g_settings.gyroSensitivityPct =
        platform::clampInt(g_settings.gyroSensitivityPct, 40, 200);
    g_settings.gyroDeadzonePct =
        platform::clampInt(g_settings.gyroDeadzonePct, 0, 20);
    g_settings.rewardMultiplier =
        platform::normalizeRewardMultiplier(g_settings.rewardMultiplier);
    g_settings.steerDeadzonePct =
        platform::clampInt(g_settings.steerDeadzonePct, 0, 25);
    g_settings.steerCurvePct =
        platform::clampInt(g_settings.steerCurvePct, 100, 200);
    g_settings.recordDurationSec =
        platform::normalizeRecordDurationSec(g_settings.recordDurationSec);
    g_settings.nfsCamDistPct =
        platform::clampInt(g_settings.nfsCamDistPct, 65, 140);
    g_settings.nfsCamHeightPct =
        platform::clampInt(g_settings.nfsCamHeightPct, 65, 140);
    g_settings.nfsCamFovOffset =
        platform::clampInt(g_settings.nfsCamFovOffset, -12, 18);
    g_settings.nfsCamDriftSwingPct =
        platform::clampInt(g_settings.nfsCamDriftSwingPct, 0, 150);
    g_settings.nfsCamRollPct =
        platform::clampInt(g_settings.nfsCamRollPct, 0, 150);
    next_shaders::syncLiveParamsFromSettings(g_settings);
    if (g_settings.joyconWheelMode != prevWheelMode) {
        applyJoyConHoldType(g_settings.joyconWheelMode);
    }
    if (g_settings.videoCaptureEnabled != prevVideoCap) {
        setNative30sRecordingEnabled(g_settings.videoCaptureEnabled);
    }
    if (g_settings.rumbleLevel == platform::RumbleLevel::Off) {
        sendZeroVibrationNow();
    }
    if (!g_settings.gyroEnabled && !g_guestAccelRequested.load()) {
        stopSixAxisSensors();
    }
    if (saveToDisk) {
        if (g_deferSettingsSave) {
            g_settingsSavePending = true;
        } else {
            saveSettingsToDisk();
            g_settingsSavePending = false;
        }
    }
}

void switchPlatformSetDeferredSave(bool defer) {
    g_deferSettingsSave = defer;
}

void switchPlatformFlushDeferredSave() {
    if (g_settingsSavePending) {
        g_settingsSavePending = false;
        saveSettingsToDisk();
    }
}

void resolveSwitchStartupSurfaceSize(int* outWidth, int* outHeight) {
    if (!g_initialized) {
        initSwitchPlatform();
    }
    const bool docked =
        (appletGetOperationMode() == AppletOperationMode_Console);
    g_isDocked.store(docked, std::memory_order_release);
    int reqW = 1280;
    int reqH = 720;
    platform::resolveTargetSurfaceSize(g_settings.resolutionMode, docked,
                                       &reqW, &reqH);
    // Only let rr3-screen.txt override when Auto is running handheld without
    // a TV 1080p switch, or when rr3-screen.txt specifies a custom test size.
    const int overrideW = gfxViewWidthOverride();
    const int overrideH = gfxViewHeightOverride();
    if (overrideW > 0 && overrideH > 0 && overrideW <= 1920 &&
        overrideH <= 1080 &&
        ((g_settings.resolutionMode == platform::ResolutionMode::Auto &&
          !docked) ||
         overrideW != 1280 || overrideH != 720)) {
        if (g_settings.resolutionMode != platform::ResolutionMode::Res1080p &&
            g_settings.resolutionMode != platform::ResolutionMode::Res720p) {
            reqW = overrideW;
            reqH = overrideH;
        }
    }
    if (outWidth != nullptr) *outWidth = reqW;
    if (outHeight != nullptr) *outHeight = reqH;
}

bool switchPlatformIsDocked() {
    return g_isDocked.load(std::memory_order_acquire);
}

bool switchPlatformIsSuspended() {
    return g_isSuspended.load(std::memory_order_acquire);
}

bool switchPlatformExitRequested() {
    return g_exitRequested.load(std::memory_order_acquire);
}

void requestSwitchPlatformExit() {
    g_exitRequested.store(true, std::memory_order_release);
}

void serviceSwitchPlatformLifecycle(void* jniEnv, void* activityObject,
                                    unsigned long long frame) {
    if (g_pendingPauseGuest.exchange(false, std::memory_order_acq_rel)) {
        if (!g_guestPausedByHost && jniEnv != nullptr &&
            activityObject != nullptr && loaderMainImageMapped()) {
            const uintptr_t focusFn = resolveMainImageExport(
                "Java_com_firemint_realracing_MainActivity_onWindowFocusChangedJNI");
            const uintptr_t pauseFn = resolveMainImageExport(
                "Java_com_firemint_realracing_MainActivity_onPauseJNI");
            if (focusFn != 0) {
                reinterpret_cast<void (*)(void*, void*, int)>(focusFn)(
                    jniEnv, activityObject, 0);
            }
            if (pauseFn != 0) {
                reinterpret_cast<void (*)(void*, void*)>(pauseFn)(
                    jniEnv, activityObject);
            }
            g_guestPausedByHost = true;
            appendGuestBootLine(kSwitchLogPath, "switch-lifecycle-pause", frame,
                                0, "focus=0 paused=1 audio=suspended");
        }
    }

    if (g_pendingResumeGuest.exchange(false, std::memory_order_acq_rel)) {
        if (g_guestPausedByHost && jniEnv != nullptr &&
            activityObject != nullptr && loaderMainImageMapped()) {
            const uintptr_t resumeFn = resolveMainImageExport(
                "Java_com_firemint_realracing_MainActivity_onResumeJNI");
            const uintptr_t focusFn = resolveMainImageExport(
                "Java_com_firemint_realracing_MainActivity_onWindowFocusChangedJNI");
            if (resumeFn != 0) {
                reinterpret_cast<void (*)(void*, void*)>(resumeFn)(
                    jniEnv, activityObject);
            }
            if (focusFn != 0) {
                reinterpret_cast<void (*)(void*, void*, int)>(focusFn)(
                    jniEnv, activityObject, 1);
            }
            g_guestPausedByHost = false;
            appendGuestBootLine(kSwitchLogPath, "switch-lifecycle-resume",
                                frame, 0, "focus=1 resumed=1 audio=active");
        }
    }
}

void stopSwitchRumble() {
    g_impactDecay = 0.0f;
    g_testPulseFrames = 0;
    sendZeroVibrationNow();
}

void triggerSwitchRumblePulse(const void* padHandle, float strength,
                              unsigned frames) {
    if (padHandle != nullptr) {
        ensureVibrationDevices(static_cast<const PadState*>(padHandle));
    }
    g_testPulseStrength = platform::clampFloat(strength, 0.1f, 0.9f);
    g_testPulseFrames = frames > 0 ? frames : 12u;
}

void updateSwitchRumble(const void* padHandle, bool inRace,
                        bool pausedOrOverlay, float speedNorm,
                        float decelSpike, float offTrackNorm,
                        float brakeInput, float throttleInput,
                        unsigned long long frame) {
    const auto* pad = static_cast<const PadState*>(padHandle);
    if (pad == nullptr) {
        return;
    }

    if (g_testPulseFrames > 0) {
        ensureVibrationDevices(pad);
        if (g_vibHandleCount > 0) {
            HidVibrationValue vals[2]{};
            vals[0].amp_low = g_testPulseStrength * 0.75f;
            vals[0].freq_low = 145.0f;
            vals[0].amp_high = g_testPulseStrength * 0.55f;
            vals[0].freq_high = 290.0f;
            vals[1] = vals[0];
            hidSendVibrationValues(g_vibHandles, vals, g_vibHandleCount);
            g_vibZeroSent = false;
        }
        --g_testPulseFrames;
        if (g_testPulseFrames == 0) {
            sendZeroVibrationNow();
        }
        return;
    }

    if (g_settings.rumbleLevel == platform::RumbleLevel::Off ||
        g_isSuspended.load(std::memory_order_acquire) || !inRace ||
        pausedOrOverlay) {
        g_impactDecay = 0.0f;
        if (!g_vibZeroSent) {
            sendZeroVibrationNow();
        }
        return;
    }

    ensureVibrationDevices(pad);
    if (g_vibHandleCount <= 0) {
        return;
    }

    if (decelSpike > g_impactDecay) {
        g_impactDecay = decelSpike;
    } else {
        g_impactDecay *= 0.78f;
        if (g_impactDecay < 0.02f) {
            g_impactDecay = 0.0f;
        }
    }

    platform::RumbleTelemetry tel{};
    tel.inRace = inRace;
    tel.pausedOrOverlay = pausedOrOverlay;
    tel.speedNorm = speedNorm;
    tel.decelSpike = decelSpike;
    tel.offTrackNorm = offTrackNorm;
    tel.brakeInput = brakeInput;
    tel.throttleInput = throttleInput;
    tel.impactDecay = g_impactDecay;
    tel.frameTick = static_cast<uint32_t>(frame);

    const platform::RumbleOutput out =
        platform::computeRacingRumble(tel, g_settings.rumbleLevel);
    if (out.ampLow <= 0.005f && out.ampHigh <= 0.005f) {
        if (!g_vibZeroSent) {
            sendZeroVibrationNow();
        }
        return;
    }

    HidVibrationValue vals[2]{};
    vals[0].amp_low = out.ampLow;
    vals[0].freq_low = out.freqLow;
    vals[0].amp_high = out.ampHigh;
    vals[0].freq_high = out.freqHigh;
    vals[1] = vals[0];
    hidSendVibrationValues(g_vibHandles, vals, g_vibHandleCount);
    g_vibZeroSent = false;
}

void setGuestAccelEnabled(bool enabled) {
    g_guestAccelRequested.store(enabled, std::memory_order_release);
}

bool guestAccelEnabled() {
    return g_guestAccelRequested.load(std::memory_order_acquire);
}

bool sampleSwitchGyro(const void* padHandle, float* outSteerAxis,
                      float* outAccelX, float* outAccelY, float* outAccelZ) {
    if (outSteerAxis != nullptr) *outSteerAxis = 0.0f;
    if (outAccelX != nullptr) *outAccelX = 0.0f;
    if (outAccelY != nullptr) *outAccelY = -9.81f;
    if (outAccelZ != nullptr) *outAccelZ = 0.0f;

    if (!g_settings.gyroEnabled || g_isSuspended.load(std::memory_order_acquire)) {
        if (g_sixAxisRunning) {
            stopSixAxisSensors();
        }
        return false;
    }

    const auto* pad = static_cast<const PadState*>(padHandle);
    if (pad == nullptr) {
        return false;
    }

    ensureSixAxisSensors(pad);
    if (!g_sixAxisRunning || g_sixAxisHandleCount <= 0) {
        return false;
    }

    HidSixAxisSensorState state{};
    bool gotSample = false;
    // For Joy-Con Dual, read right Joy-Con (handle[1]) first or fall back to handle[0].
    for (s32 i = g_sixAxisHandleCount - 1; i >= 0; --i) {
        HidSixAxisSensorState s{};
        if (hidGetSixAxisSensorStates(g_sixAxisHandles[i], &s, 1) > 0 &&
            (s.attributes & HidSixAxisSensorAttribute_IsConnected) != 0) {
            state = s;
            gotSample = true;
            break;
        }
    }
    if (!gotSample) {
        // Fallback without attribute gate (some emulators leave attributes=0).
        if (hidGetSixAxisSensorStates(g_sixAxisHandles[0], &state, 1) == 0) {
            return false;
        }
    }

    const float ax = state.acceleration.x;
    const float ay = state.acceleration.y;
    const float az = state.acceleration.z;
    const float gz = state.angular_velocity.z;

    platform::JoyConWheelOrientation orient =
        platform::JoyConWheelOrientation::Upright;
    if (g_sixAxisStyle == HidNpadStyleTag_NpadJoyLeft ||
        g_sixAxisStyle == HidNpadStyleTag_NpadJoyRight) {
        HidNpadJoyHoldType holdType = HidNpadJoyHoldType_Vertical;
        const bool horizHold =
            g_settings.joyconWheelMode ||
            (R_SUCCEEDED(hidGetNpadJoyHoldType(&holdType)) &&
             holdType == HidNpadJoyHoldType_Horizontal);
        if (horizHold) {
            orient = (g_sixAxisStyle == HidNpadStyleTag_NpadJoyLeft)
                         ? platform::JoyConWheelOrientation::HorizontalLeft
                         : platform::JoyConWheelOrientation::HorizontalRight;
        }
    }

    const platform::GyroSteerInput gi =
        platform::mapGyroForOrientation(ax, ay, az, gz, orient);

    if (outAccelX != nullptr) *outAccelX = gi.accelX * 9.81f;
    if (outAccelY != nullptr) *outAccelY = gi.accelY * 9.81f;
    if (outAccelZ != nullptr) *outAccelZ = gi.accelZ * 9.81f;

    if (outSteerAxis != nullptr) {
        // Auto-capture neutral holding tilt on race start / gyro activation so
        // holding the handheld or Joy-Con at a slight natural roll never causes
        // subtle steering pull.
        const float rawTiltRad = std::atan2(
            gi.accelX, std::sqrt(gi.accelY * gi.accelY + gi.accelZ * gi.accelZ));
        static bool s_gyroNeutralCalibrated = false;
        static float s_gyroNeutralTiltRad = 0.0f;
        if (g_gyroNeutralResetRequested.exchange(false, std::memory_order_acq_rel)) {
            s_gyroNeutralCalibrated = false;
        }
        if (!s_gyroNeutralCalibrated) {
            // Clamp neutral offset to +/-25 deg (+/-0.436 rad) so extreme twists don't latch.
            s_gyroNeutralTiltRad = platform::clampFloat(rawTiltRad, -0.436f, 0.436f);
            s_gyroNeutralCalibrated = true;
        }
        const float relTilt = rawTiltRad - s_gyroNeutralTiltRad;
        // Re-project accelX/accelYZ for computeGyroSteering using calibrated tilt angle.
        platform::GyroSteerInput calGi = gi;
        const float yzMag = std::sqrt(gi.accelY * gi.accelY + gi.accelZ * gi.accelZ);
        const float totalMag = std::sqrt(gi.accelX * gi.accelX + yzMag * yzMag);
        if (totalMag > 0.1f) {
            calGi.accelX = std::sin(relTilt) * totalMag;
            const float cosMag = std::cos(relTilt) * totalMag;
            if (yzMag > 0.01f) {
                const float ratio = cosMag / yzMag;
                calGi.accelY = gi.accelY * ratio;
                calGi.accelZ = gi.accelZ * ratio;
            } else {
                calGi.accelY = -cosMag;
                calGi.accelZ = 0.0f;
            }
        }
        *outSteerAxis = platform::computeGyroSteering(
            calGi, g_settings.gyroSensitivityPct, g_settings.gyroDeadzonePct,
            g_settings.gyroInvert);
    }
    return true;
}

void resetSwitchGyroNeutral() {
    g_gyroNeutralResetRequested.store(true, std::memory_order_release);
}

void queueSwitchKeyboardRequest(uint64_t callbackPtr, int maxLength,
                                bool uppercaseOnly, bool alphaNumericOnly,
                                bool isPassword, const char* initialText) {
    mutexLock(&g_kbdMutex);
    g_kbdReq.pending = true;
    g_kbdReq.callbackPtr = callbackPtr;
    g_kbdReq.maxLength = maxLength;
    g_kbdReq.uppercaseOnly = uppercaseOnly;
    g_kbdReq.alphaNumericOnly = alphaNumericOnly;
    g_kbdReq.isPassword = isPassword;
    g_kbdReq.initialText[0] = '\0';
    if (initialText != nullptr) {
        std::snprintf(g_kbdReq.initialText, sizeof(g_kbdReq.initialText), "%s",
                      initialText);
    }
    mutexUnlock(&g_kbdMutex);
    appendGuestBootLine(kSwitchLogPath, "swkbd-queued", 0, callbackPtr,
                        g_kbdReq.initialText);
}

void cancelSwitchKeyboardRequest() {
    mutexLock(&g_kbdMutex);
    g_kbdReq.pending = false;
    g_kbdReq.active = false;
    mutexUnlock(&g_kbdMutex);
}

bool switchKeyboardActive() {
    mutexLock(&g_kbdMutex);
    const bool active = g_kbdReq.pending || g_kbdReq.active;
    mutexUnlock(&g_kbdMutex);
    return active;
}

bool serviceSwitchKeyboardRequest(void* jniEnv, void* activityObject,
                                  unsigned long long frame) {
    KeyboardRequest req{};
    mutexLock(&g_kbdMutex);
    if (!g_kbdReq.pending) {
        mutexUnlock(&g_kbdMutex);
        return false;
    }
    req = g_kbdReq;
    g_kbdReq.pending = false;
    g_kbdReq.active = true;
    mutexUnlock(&g_kbdMutex);

    char rawOut[256]{};
    const Result rc = runModalSwkbd(
        "Real Racing 3", nullptr, req.initialText, req.maxLength, -1,
        req.isPassword, rawOut, sizeof(rawOut));

    char filtered[256]{};
    const char* src = R_SUCCEEDED(rc) ? rawOut : req.initialText;
    platform::filterKeyboardText(src, filtered, sizeof(filtered),
                                 req.maxLength, req.uppercaseOnly,
                                 req.alphaNumericOnly, req.isPassword);

    if (jniEnv != nullptr && activityObject != nullptr &&
        loaderMainImageMapped()) {
        void* jstr = guestNewJniStringUtf(filtered);
        const uintptr_t updateFn = resolveMainImageExport(
            "Java_com_firemint_realracing_MainActivity_onKeyboardInputUpdate");
        const uintptr_t doneFn = resolveMainImageExport(
            "Java_com_firemint_realracing_MainActivity_onKeyboardInputDone");
        if (updateFn != 0 && jstr != nullptr) {
            reinterpret_cast<void (*)(void*, void*, void*, int64_t)>(updateFn)(
                jniEnv, activityObject, jstr,
                static_cast<int64_t>(req.callbackPtr));
        }
        if (doneFn != 0 && jstr != nullptr) {
            reinterpret_cast<void (*)(void*, void*, void*, int64_t)>(doneFn)(
                jniEnv, activityObject, jstr,
                static_cast<int64_t>(req.callbackPtr));
        }
    }

    mutexLock(&g_kbdMutex);
    g_kbdReq.active = false;
    mutexUnlock(&g_kbdMutex);

    char diag[160];
    std::snprintf(diag, sizeof(diag), "rc=0x%x text_len=%u",
                  static_cast<unsigned>(rc),
                  static_cast<unsigned>(std::strlen(filtered)));
    appendGuestBootLine(kSwitchLogPath, "swkbd-done", frame, req.callbackPtr,
                        diag);
    return true;
}

bool promptSwitchTextInput(const char* headerText, const char* subText,
                           char* inOutText, size_t outSize, int maxLength) {
    if (inOutText == nullptr || outSize == 0) {
        return false;
    }
    char rawOut[256]{};
    const Result rc = runModalSwkbd(
        headerText, subText, inOutText, maxLength, 0, false,
        rawOut, sizeof(rawOut));
    if (R_FAILED(rc)) {
        return false;
    }
    platform::sanitizePlayerName(rawOut, inOutText, outSize);
    return true;
}

}  // namespace rr3
