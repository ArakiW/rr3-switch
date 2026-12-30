"""Contract and host C++ behavioral tests for Switch native platform features:
- rr3-switch.conf parsing and formatting roundtrip
- Native Docked 1080p vs Handheld 720p surface resolution policy
- Zero-drift SixAxis gyro steering math
- Telemetry-driven HD Rumble synthesis
- Software keyboard (swkbd) text sanitization
- AppletHook lifecycle & audio suspend wiring in source files
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
HEADER = REPO / "native-switch" / "include" / "rr3" / "switch_platform.hpp"
SOURCE = REPO / "native-switch" / "source" / "switch_platform.cpp"
VIEW_PROBE = REPO / "native-switch" / "source" / "guest_view_probe.cpp"
FMOD_AUDOUT = REPO / "native-switch" / "source" / "fmod_audout.cpp"
GUEST_INPUT = REPO / "native-switch" / "source" / "guest_input.cpp"
JNI_BRIDGE = REPO / "native-switch" / "source" / "jni_bridge.cpp"
CURRENCY_SRC = REPO / "native-switch" / "source" / "guest_currency.cpp"
CONF_EXAMPLE = REPO / "native-switch" / "card" / "rr3-switch.conf.example"


def find_host_cxx() -> str | None:
    for name in ("g++", "clang++", "c++"):
        found = shutil.which(name)
        if found:
            return found
    msys_gxx = REPO / ".tools" / "devkitPro" / "msys64" / "ucrt64" / "bin" / "g++.exe"
    if msys_gxx.is_file():
        return str(msys_gxx)
    msys_usr = REPO / ".tools" / "devkitPro" / "msys64" / "usr" / "bin" / "g++.exe"
    if msys_usr.is_file():
        return str(msys_usr)
    return None


class SwitchPlatformContractTest(unittest.TestCase):
    def test_source_wiring_contracts(self):
        self.assertTrue(HEADER.is_file())
        self.assertTrue(SOURCE.is_file())
        self.assertTrue(CONF_EXAMPLE.is_file())

        src_text = SOURCE.read_text(encoding="utf-8", errors="replace")
        for token in (
            "appletHook(",
            "appletUnhook(",
            "AppletHookType_OnFocusState",
            "AppletHookType_OnResume",
            "AppletHookType_OnOperationMode",
            "AppletHookType_OnExitRequest",
            "hidInitializeVibrationDevices(",
            "hidSendVibrationValues(",
            "hidGetSixAxisSensorHandles(",
            "hidStartSixAxisSensor(",
            "hidGetSixAxisSensorStates(",
            "swkbdCreate(",
            "swkbdShow(",
            "swkbdClose(",
            "audout::setSuspended(",
        ):
            self.assertIn(token, src_text, f"Missing Switch API call: {token}")

        vp_text = VIEW_PROBE.read_text(encoding="utf-8", errors="replace")
        for token in (
            "rr3::initSwitchPlatform()",
            "rr3::chooseSwitchEglConfig(",
            "nwindowSetDimensions(",
            "gfxSetRealSurfaceSize(",
            "rr3::serviceSwitchPlatformLifecycle(",
            "rr3::switchPlatformIsSuspended()",
            "rr3::serviceSwitchKeyboardRequest(",
            "rr3::shutdownSwitchPlatform()",
        ):
            self.assertIn(token, vp_text, f"Missing view probe wiring: {token}")

        splash_text = (REPO / "native-switch" / "source" / "boot_splash.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        self.assertIn("rr3::gfxSetExperimentalUltra(", splash_text)
        self.assertIn("view-egl-exp-msaa", splash_text)

        gles_text = (REPO / "native-switch" / "source" / "gfx" / "gfx_gles.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        self.assertIn("gfx-exp-aniso", gles_text)
        self.assertIn("applyExperimentalAnisoIfEnabled", gles_text)
        self.assertIn("__wrap_glTexParameteri", gles_text)
        self.assertIn("kGlLinearMipmapLinear", gles_text)

        pthread_text = (REPO / "native-switch" / "source" / "pthread_bridge.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        self.assertIn("kHostMinimumStackSize", pthread_text)
        self.assertIn("pthread_attr_setstacksize(&hostAttribute, hostStackSize)", pthread_text)

        gfs_text = (REPO / "native-switch" / "source" / "guest_filesystem.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        for token in (
            "SaveResetReport resetGuestSaveData()",
            "applyPendingSaveResetOnBoot()",
            "isLockedSaveWritePath(",
            "save/reset-pending.flag",
            "save/reset-backup",
            "hd-vehicles.romfs",
            "tryWriteHdVehicleTexturePath(",
            "hdVehiclesPackMounted()",
        ):
            self.assertIn(token, gfs_text, f"Missing fs/HD-pack logic: {token}")

        cas_text = (REPO / "native-switch" / "source" / "gfx" / "cas_sharpen.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        self.assertIn("applyCasSharpenPass(", cas_text)
        self.assertIn("glCopyTexSubImage2D(", cas_text)
        self.assertIn("applyCasSharpenPass(", vp_text)
        self.assertIn("gfxSetAnisoTrilinearEnabled(", vp_text)

        curr_text = (REPO / "native-switch" / "source" / "guest_currency.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        for token in (
            "SHARPEN (CAS)",
            "HD CAR TEXTURE PACK: ACTIVE",
            "DISMISS TUTORIAL (UNSTUCK)",
            "dismissGuestTutorialSpotlight(",
            "RESET SAVE (NEW GAME + BACKUP)",
            "PRESS A AGAIN TO WIPE SAVE!",
            "resetGuestSaveData()",
            "requestSwitchPlatformExit()",
        ):
            self.assertIn(token, curr_text, f"Missing RESET SAVE menu wiring: {token}")

        aud_text = FMOD_AUDOUT.read_text(encoding="utf-8", errors="replace")
        self.assertIn("void setSuspended(bool value)", aud_text)

        inp_text = GUEST_INPUT.read_text(encoding="utf-8", errors="replace")
        self.assertIn("sampleSwitchGyro(", inp_text)
        self.assertIn("updateSwitchRumble(", inp_text)
        self.assertNotIn(
            "Java_com_firemint_realracing_Input_updateAccelValues",
            inp_text,
            "Raw Switch gravity must never be forwarded into RR3 Input_updateAccelValues",
        )

        sw_text = (REPO / "native-switch" / "source" / "switch_platform.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        self.assertNotIn(
            "g_settings.gyroEnabled || g_guestAccelRequested",
            sw_text,
            "SixAxis sensors must only poll when user enables gyroEnabled",
        )

        jni_text = JNI_BRIDGE.read_text(encoding="utf-8", errors="replace")
        for token in (
            "isAccelerometerAvailable",
            "enableAccelerometer",
            "showKeyboardInput",
            "hideKeyboardInput",
            "isKeyboardInputShown",
            "queueSwitchKeyboardRequest(",
        ):
            self.assertIn(token, jni_text, f"Missing JNI bridge hook: {token}")

        cur_text = CURRENCY_SRC.read_text(encoding="utf-8", errors="replace")
        self.assertIn("2:SWITCH", cur_text)
        self.assertIn("GRAPHICS", cur_text)
        self.assertIn("PLAYER NAME", cur_text)
        self.assertIn("EXP:NEXT RUN", cur_text)

        hdr_text = HEADER.read_text(encoding="utf-8", errors="replace")
        self.assertIn("ULTRA+ (EXP)", hdr_text)
        self.assertIn("promptSwitchTextInput(", cur_text)
        self.assertIn("TEST HD RUMBLE PULSE", cur_text)
        self.assertIn("updateSwitchPlatformSettings(", cur_text)

        gfs_text = (REPO / "native-switch" / "source" / "guest_filesystem.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        self.assertIn("maybeSubstituteShaderFeatures(", gfs_text)
        self.assertIn("AAA-SimRigTV-MaxEffects", gfs_text)
        self.assertIn("hd-vehicles-1.romfs", gfs_text)
        self.assertIn("hd-vehicles-2.romfs", gfs_text)
        self.assertIn("rr3hd0", gfs_text)
        self.assertIn("rr3hd1", gfs_text)

        name_patch = (REPO / "native-switch" / "source" / "player_name_patch.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        for token in (
            "0x1F6D5D0ULL",
            "0x1F66DF8ULL",
            "0x1F634B0ULL",
            "0x1CAF450ULL",
            "0x1F7E8B0ULL",
            "rr3MemberGetNameTrampoline",
        ):
            self.assertIn(token, name_patch)

    def test_host_cpp_switch_platform_math_and_config(self):
        cxx = find_host_cxx()
        if cxx is None:
            self.skipTest("No host C++ compiler found")

        driver_cpp = r'''
#include "rr3/switch_platform.hpp"
#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>

int main() {
    using namespace rr3::platform;

    // 1. Resolution policy
    int w = 0, h = 0;
    resolveTargetSurfaceSize(ResolutionMode::Auto, false, &w, &h);
    assert(w == 1280 && h == 720);
    resolveTargetSurfaceSize(ResolutionMode::Auto, true, &w, &h);
    assert(w == 1920 && h == 1080);
    resolveTargetSurfaceSize(ResolutionMode::Res720p, true, &w, &h);
    assert(w == 1280 && h == 720);
    resolveTargetSurfaceSize(ResolutionMode::Res1080p, false, &w, &h);
    assert(w == 1920 && h == 1080);

    // 2. Config parse + format roundtrip
    SwitchSettings cfg{};
    assert(cfg.graphicsPreset == GraphicsPreset::SwitchUltra);
    parseSwitchConfigLine("resolution=1080p", cfg);
    parseSwitchConfigLine("rumble=high", cfg);
    parseSwitchConfigLine("gyro=on", cfg);
    parseSwitchConfigLine("gyro_sensitivity=140", cfg);
    parseSwitchConfigLine("gyro_deadzone=6", cfg);
    parseSwitchConfigLine("gyro_invert=1", cfg);
    parseSwitchConfigLine("graphics=ios", cfg);
    parseSwitchConfigLine("player_name=  Araki W 2026  ", cfg);
    assert(cfg.resolutionMode == ResolutionMode::Res1080p);
    assert(cfg.rumbleLevel == RumbleLevel::High);
    assert(cfg.gyroEnabled == true);
    assert(cfg.gyroSensitivityPct == 140);
    assert(cfg.gyroDeadzonePct == 6);
    assert(cfg.gyroInvert == true);
    assert(cfg.graphicsPreset == GraphicsPreset::IosPro);
    assert(std::strcmp(cfg.playerName, "Araki W 2026") == 0);

    // UTF-8 Chinese name + boundary truncation safety
    parseSwitchConfigLine("player_name=\"\xE6\x9E\x81\xE9\x80\x9F\xE8\xBD\xA6\xE6\x89\x8B\"", cfg);
    assert(std::strcmp(cfg.playerName, "\xE6\x9E\x81\xE9\x80\x9F\xE8\xBD\xA6\xE6\x89\x8B") == 0);
    char trunc[5]{};
    // 2 Chinese chars = 6 bytes; 5-byte buffer holds 1 complete 3-byte char + NUL
    const size_t tlen = sanitizePlayerName("\xE8\xBD\xA6\xE6\x89\x8B", trunc, sizeof(trunc));
    assert(tlen == 3 && std::strcmp(trunc, "\xE8\xBD\xA6") == 0);
    char prev[32]{};
    formatPlayerNameAsciiPreview("", prev, sizeof(prev));
    assert(std::strcmp(prev, "DEFAULT (GUEST)") == 0);
    formatPlayerNameAsciiPreview("ArakiW", prev, sizeof(prev));
    assert(std::strcmp(prev, "ArakiW") == 0);
    formatPlayerNameAsciiPreview(cfg.playerName, prev, sizeof(prev));
    assert(std::strcmp(prev, "CUSTOM (UTF-8)") == 0);

    char buf[768]{};
    const size_t n = formatSwitchConfig(cfg, buf, sizeof(buf));
    assert(n > 40);
    SwitchSettings rt{};
    const char* p = buf;
    while (*p != '\0') {
        const char* nl = std::strchr(p, '\n');
        char line[128]{};
        size_t len = nl ? static_cast<size_t>(nl - p) : std::strlen(p);
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        std::memcpy(line, p, len);
        line[len] = '\0';
        parseSwitchConfigLine(line, rt);
        if (!nl) break;
        p = nl + 1;
    }
    assert(rt.resolutionMode == cfg.resolutionMode);
    assert(rt.rumbleLevel == cfg.rumbleLevel);
    assert(rt.gyroEnabled == cfg.gyroEnabled);
    assert(rt.gyroSensitivityPct == cfg.gyroSensitivityPct);
    assert(rt.gyroDeadzonePct == cfg.gyroDeadzonePct);
    assert(rt.gyroInvert == cfg.gyroInvert);
    assert(rt.graphicsPreset == cfg.graphicsPreset);
    assert(std::strcmp(rt.playerName, cfg.playerName) == 0);

    // Clearing via player_name= restores empty default; graphics=default/ultra/ultra_exp parses
    parseSwitchConfigLine("graphics=default", rt);
    assert(rt.graphicsPreset == GraphicsPreset::Default);
    parseSwitchConfigLine("graphics=ultra", rt);
    assert(rt.graphicsPreset == GraphicsPreset::SwitchUltra);
    parseSwitchConfigLine("graphics=ultra_exp", rt);
    assert(rt.graphicsPreset == GraphicsPreset::UltraExp);
    assert(std::strcmp(graphicsPresetName(rt.graphicsPreset), "ultra_exp") == 0);
    assert(std::strcmp(graphicsPresetDisplayName(rt.graphicsPreset), "ULTRA+ (EXP)") == 0);
    parseSwitchConfigLine("graphics=extreme", rt);
    assert(rt.graphicsPreset == GraphicsPreset::UltraExp);
    parseSwitchConfigLine("player_name=", rt);
    assert(rt.playerName[0] == '\0');

    // 3. Zero-drift gyro steering math
    GyroSteerInput flat{0.0f, -1.0f, 0.0f, 0.0f};
    assert(std::fabs(computeGyroSteering(flat, 100, 4, false)) < 1e-5f);

    // Slight tilt within deadzone -> 0
    GyroSteerInput tiny{0.01f, -1.0f, 0.0f, 0.0f};
    assert(std::fabs(computeGyroSteering(tiny, 100, 4, false)) < 1e-5f);

    // Tilt left vs right are symmetric and invert flips sign
    GyroSteerInput tiltRight{0.35f, -0.936f, 0.0f, 0.0f};
    GyroSteerInput tiltLeft{-0.35f, -0.936f, 0.0f, 0.0f};
    const float sr = computeGyroSteering(tiltRight, 100, 4, false);
    const float sl = computeGyroSteering(tiltLeft, 100, 4, false);
    const float sInv = computeGyroSteering(tiltRight, 100, 4, true);
    assert(sr > 0.35f && sr < 0.75f);
    assert(std::fabs(sr + sl) < 1e-4f);
    assert(std::fabs(sr + sInv) < 1e-4f);

    // Higher sensitivity increases output, clamped to [-1, 1]
    const float srHigh = computeGyroSteering(tiltRight, 200, 4, false);
    assert(srHigh > sr && srHigh <= 1.0f);

    // 4. HD Rumble telemetry math
    RumbleTelemetry tel{};
    // Outside race -> zero
    RumbleOutput ro = computeRacingRumble(tel, RumbleLevel::High);
    assert(ro.ampLow == 0.0f && ro.ampHigh == 0.0f);

    // Inside race, high-speed cruise -> subtle texture
    tel.inRace = true;
    tel.speedNorm = 0.85f;
    tel.throttleInput = 1.0f;
    ro = computeRacingRumble(tel, RumbleLevel::Medium);
    assert(ro.ampHigh > 0.01f && ro.ampHigh < 0.12f);

    // Off-track curb -> clearly stronger than cruise
    tel.offTrackNorm = 0.8f;
    RumbleOutput curb = computeRacingRumble(tel, RumbleLevel::Medium);
    assert(curb.ampLow > ro.ampLow * 2.0f);

    // Collision impulse -> strongest feedback
    tel.decelSpike = 0.9f;
    RumbleOutput crash = computeRacingRumble(tel, RumbleLevel::High);
    assert(crash.ampLow > 0.60f && crash.ampLow <= 0.90f);

    // Rumble OFF or paused -> strictly zero
    RumbleOutput off = computeRacingRumble(tel, RumbleLevel::Off);
    assert(off.ampLow == 0.0f && off.ampHigh == 0.0f);
    tel.pausedOrOverlay = true;
    RumbleOutput paused = computeRacingRumble(tel, RumbleLevel::High);
    assert(paused.ampLow == 0.0f && paused.ampHigh == 0.0f);

    // 5. Keyboard text filter
    char out[64]{};
    filterKeyboardText("Araki_W! 2026", out, sizeof(out), 8, true, true, false);
    assert(std::strcmp(out, "ARAKIW20") == 0);
    filterKeyboardText("Hello World!", out, sizeof(out), 32, false, false, true);
    assert(std::strcmp(out, "Hello World") == 0);

    std::cout << "SWITCH_PLATFORM_HOST_OK\n";
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            src = td_path / "test_switch_platform.cpp"
            exe = td_path / "test_switch_platform.exe"
            src.write_text(driver_cpp, encoding="utf-8")
            cmd = [
                cxx,
                "-std=c++20",
                "-Wall",
                "-Wextra",
                f"-I{REPO / 'native-switch' / 'include'}",
                str(src),
                "-o",
                str(exe),
            ]
            comp = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(
                comp.returncode, 0, f"Compile failed:\n{comp.stderr}\n{comp.stdout}"
            )
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stderr}")
            self.assertIn("SWITCH_PLATFORM_HOST_OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
