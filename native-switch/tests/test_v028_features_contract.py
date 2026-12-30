"""Contract and host C++ unit tests for v0.28.0 Switch features:
- Right-stick linear throttle/brake math (computeRightStickPedals)
- Steering deadzone & progressive linearity curve (computeShapedAxis)
- Official Switch Joy-Con Wheel horizontal gyro orientation remapping & presets
- Full custom button remapping enum/parsing/formatting & rr3-switch.conf roundtrip
- Reward multiplier stepping & bonus computation (1x..100x)
- FreeType UTF-8 Chinese/English 3-tab overlay (zero std::mutex)
- Regular-race manual paddle shifting (tweakables + joystick_config.txt)
- Pre-seal Time Trial best-time wipe & zero-heal patches in multi_dso_linker.cpp
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SWITCH_PLATFORM_HPP = REPO / "native-switch" / "include" / "rr3" / "switch_platform.hpp"
SWITCH_PLATFORM_CPP = REPO / "native-switch" / "source" / "switch_platform.cpp"
SWITCH_RECORDER_HPP = REPO / "native-switch" / "include" / "rr3" / "switch_recorder.hpp"
SWITCH_RECORDER_CPP = REPO / "native-switch" / "source" / "switch_recorder.cpp"
GUEST_CURRENCY_HPP = REPO / "native-switch" / "include" / "rr3" / "guest_currency.hpp"
GUEST_CURRENCY_CPP = REPO / "native-switch" / "source" / "guest_currency.cpp"
GUEST_INPUT_CPP = REPO / "native-switch" / "source" / "guest_input.cpp"
GUEST_FS_CPP = REPO / "native-switch" / "source" / "guest_filesystem.cpp"
LINKER_CPP = REPO / "native-switch" / "source" / "multi_dso_linker.cpp"
CONF_EXAMPLE = REPO / "native-switch" / "card" / "rr3-switch.conf.example"


def find_host_cxx() -> str | None:
    for name in ("g++", "clang++", "c++"):
        found = shutil.which(name)
        if found:
            return found
    for rel in (
        ".tools/devkitPro/msys64/ucrt64/bin/g++.exe",
        ".tools/devkitPro/msys64/usr/bin/g++.exe",
    ):
        cand = REPO / rel
        if cand.is_file():
            return str(cand)
    return None


def strip_cpp_comments(text: str) -> str:
    out_lines = []
    for line in text.splitlines():
        idx = line.find("//")
        out_lines.append(line[:idx] if idx >= 0 else line)
    return "\n".join(out_lines)


class V028FeaturesContractTest(unittest.TestCase):
    def test_source_wiring_and_safety_invariants(self):
        cur_cpp = GUEST_CURRENCY_CPP.read_text(encoding="utf-8", errors="replace")
        cur_code = strip_cpp_comments(cur_cpp)
        for token in (
            "FT_Init_FreeType",
            "FT_New_Face",
            "NotoSansCJKsc-RR3Bootstrap.otf",
            "releaseGuestMoneyOverlayGl",
            "overlayChinese",
            "3:驾驶改键",
            "3:CONTROLS",
            "0x1F6D670ULL",
            "0x1460C48ULL",
            "0x144C63CULL",
            "0x268",
            "0x269",
            "0xD20D98ULL",
            "0xD20700ULL",
            "0x88ULL",
            "pumpRewardMultiplier",
            "computeRewardBonus",
            "syncGuestManualTransmission",
            "kGearSelectionManual = 2",
            "kGearSelectionAuto = 0",
            "resetGuestSaveData",
        ):
            self.assertIn(token, cur_cpp, f"Missing guest_currency token: {token}")
        self.assertNotIn("const int desired = enabled ? 1 : 0;", cur_code)
        self.assertNotIn("#include <mutex>", cur_code)
        self.assertNotIn("std::mutex", cur_code)

        tt_cpp = (REPO / "native-switch" / "source" / "timetrial_mode.cpp").read_text(
            encoding="utf-8", errors="replace"
        )
        tt_code = strip_cpp_comments(tt_cpp)
        for token in (
            "kGbGearSelectModeOff = 0x2A0ULL",
            "manual-gearbox-live-sync",
            "const int32_t wantMode = (sw.manualTransmission && liveNgBefore != 1) ? 2 : 0;",
        ):
            self.assertIn(token, tt_cpp, f"Missing timetrial_mode manual shift token: {token}")
        self.assertNotIn("#include <mutex>", tt_code)
        self.assertNotIn("std::mutex", tt_code)

        fs_cpp = GUEST_FS_CPP.read_text(encoding="utf-8", errors="replace")
        fs_code = strip_cpp_comments(fs_cpp)
        for token in (
            "[[gnu::noinline]] bool maybeSubstituteJoystickConfig(",
            "joystick_config.txt",
            "joystick_config.switch.txt",
            "upshift = button 4",
            "downshift = button 5",
            "joystick-config-substitute",
        ):
            self.assertIn(token, fs_cpp, f"Missing guest_filesystem token: {token}")
        self.assertNotIn("#include <mutex>", fs_code)
        self.assertNotIn("std::mutex", fs_code)

        inp_cpp = GUEST_INPUT_CPP.read_text(encoding="utf-8", errors="replace")
        inp_code = strip_cpp_comments(inp_cpp)
        for token in (
            "HidNpadButton_AnySL",
            "HidNpadButton_AnySR",
            "computeRightStickPedals(",
            "computeShapedAxis(",
            "keyThrottle",
            "keyBrake",
            "keyUpshift",
            "keyDownshift",
            "keyCamera",
            "keyRearView",
            "keyPause",
            "rightStickPedal",
        ):
            self.assertIn(token, inp_cpp, f"Missing guest_input token: {token}")
        self.assertNotIn("#include <mutex>", inp_code)
        self.assertNotIn("std::mutex", inp_code)

        plat_cpp = SWITCH_PLATFORM_CPP.read_text(encoding="utf-8", errors="replace")
        for token in (
            "hidEnableUsbFullKeyController(true)",
            "hidSetNpadJoyHoldType(",
            "HidNpadJoyHoldType_Horizontal",
            "hidSetNpadJoyAssignmentModeSingleByDefault(",
            "hidSetNpadJoyAssignmentModeDual(",
            "mapGyroForOrientation(",
            "JoyConWheelOrientation::HorizontalLeft",
            "JoyConWheelOrientation::HorizontalRight",
        ):
            self.assertIn(token, plat_cpp, f"Missing switch_platform token: {token}")

        linker_text = LINKER_CPP.read_bytes().decode("utf-8", errors="replace")
        for token in (
            "applyMainGamePreSealPatches(",
            "0xDA2A68ULL",
            "0x360000A0U",
            "0xD503201FU",
            "0x9B9ECCULL",
            "0x3100051FU",
            "0x7100011FU",
            "0x9B9ED0ULL",
            "0x54000080U",
            "0x5400008DU",
            "timetrial-best-patch-applied",
        ):
            self.assertIn(token, linker_text, f"Missing multi_dso_linker patch token: {token}")
        # Verify applyMainGamePreSealPatches runs BEFORE both mappers.
        call_pos = linker_text.find("applyMainGamePreSealPatches(image);")
        seg_pos = linker_text.find("? mapSegmentedImages(&result)")
        self.assertGreater(call_pos, 0)
        self.assertGreater(seg_pos, call_pos, "Pre-seal patch must execute before mapping!")

        conf_text = CONF_EXAMPLE.read_text(encoding="utf-8", errors="replace")
        for key in (
            "overlay_lang",
            "reward_multiplier",
            "manual_transmission",
            "right_stick_pedal",
            "joycon_wheel",
            "steer_deadzone",
            "steer_curve",
            "key_throttle",
            "key_brake",
            "key_upshift",
            "key_downshift",
            "key_camera",
            "key_rear_view",
            "key_pause",
            "video_capture",
            "record_duration",
        ):
            self.assertIn(key, conf_text, f"Missing key in rr3-switch.conf.example: {key}")

        rec_cpp = SWITCH_RECORDER_CPP.read_text(encoding="utf-8", errors="replace")
        rec_code = strip_cpp_comments(rec_cpp)
        for token in (
            "appletIsGamePlayRecordingSupported(",
            "appletInitializeGamePlayRecording(",
            "appletSetGamePlayRecordingState(",
            "grcdInitialize(",
            "grcdBegin(",
            "grcdTransfer(",
            "GrcStream_Video",
            "GrcStream_Audio",
            "MkvStreamMuxer",
            "recordings",
        ):
            self.assertIn(token, rec_cpp, f"Missing switch_recorder token: {token}")
        self.assertNotIn("#include <mutex>", rec_code)
        self.assertNotIn("std::mutex", rec_code)

    def test_host_cpp_v028_math_and_config_roundtrip(self):
        cxx = find_host_cxx()
        if cxx is None:
            self.skipTest("No host C++ compiler found")

        cpp_src = r"""
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include "rr3/switch_platform.hpp"
#include "rr3/switch_recorder.hpp"
#include "rr3/guest_currency.hpp"

using namespace rr3::platform;

static bool approx(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

int main() {
    // 1. Default settings & config roundtrip
    SwitchSettings s{};
    assert(s.overlayChinese == true);
    assert(s.rewardMultiplier == 1);
    assert(s.manualTransmission == false);
    assert(s.rightStickPedal == false);
    assert(s.joyconWheelMode == false);
    assert(s.steerDeadzonePct == 12);
    assert(s.steerCurvePct == 100);
    assert(s.keyThrottle == SwitchBindButton::ZR);
    assert(s.keyBrake == SwitchBindButton::ZL);
    assert(s.keyUpshift == SwitchBindButton::R);
    assert(s.keyDownshift == SwitchBindButton::L);

    s.overlayChinese = false;
    s.rewardMultiplier = 20;
    s.manualTransmission = true;
    s.rightStickPedal = true;
    s.joyconWheelMode = true;
    s.steerDeadzonePct = 15;
    s.steerCurvePct = 160;
    s.keyThrottle = SwitchBindButton::SR;
    s.keyBrake = SwitchBindButton::SL;
    s.keyUpshift = SwitchBindButton::X;
    s.keyDownshift = SwitchBindButton::Y;
    s.keyCamera = SwitchBindButton::A;
    s.keyRearView = SwitchBindButton::B;
    s.keyPause = SwitchBindButton::Minus;
    s.videoCaptureEnabled = false;
    s.recordDurationSec = 600;

    char buf[768];
    const size_t n = formatSwitchConfig(s, buf, sizeof(buf));
    assert(n > 100 && n < sizeof(buf) - 64);

    SwitchSettings parsed{};
    const char* p = buf;
    while (*p != '\0') {
        const char* nl = std::strchr(p, '\n');
        std::string line = nl ? std::string(p, static_cast<size_t>(nl - p)) : std::string(p);
        parseSwitchConfigLine(line.c_str(), parsed);
        p = nl ? (nl + 1) : (p + line.size());
    }
    assert(parsed.overlayChinese == false);
    assert(parsed.rewardMultiplier == 20);
    assert(parsed.manualTransmission == true);
    assert(parsed.rightStickPedal == true);
    assert(parsed.joyconWheelMode == true);
    assert(parsed.steerDeadzonePct == 15);
    assert(parsed.steerCurvePct == 160);
    assert(parsed.keyThrottle == SwitchBindButton::SR);
    assert(parsed.keyBrake == SwitchBindButton::SL);
    assert(parsed.keyUpshift == SwitchBindButton::X);
    assert(parsed.keyDownshift == SwitchBindButton::Y);
    assert(parsed.keyCamera == SwitchBindButton::A);
    assert(parsed.keyRearView == SwitchBindButton::B);
    assert(parsed.keyPause == SwitchBindButton::Minus);
    assert(parsed.videoCaptureEnabled == false);
    assert(parsed.recordDurationSec == 600);

    // 2. Joy-Con Wheel preset & reset defaults
    SwitchSettings w{};
    applyJoyConWheelPreset(w);
    assert(w.joyconWheelMode == true);
    assert(w.gyroEnabled == true);
    assert(w.keyThrottle == SwitchBindButton::SR);
    assert(w.keyBrake == SwitchBindButton::SL);
    assert(w.keyUpshift == SwitchBindButton::A);
    assert(w.keyDownshift == SwitchBindButton::X);
    resetDefaultKeyMap(w);
    assert(w.keyThrottle == SwitchBindButton::ZR);
    assert(w.keyBrake == SwitchBindButton::ZL);

    // 3. Button name <-> enum roundtrip for all enum entries
    for (int i = 0; i <= static_cast<int>(SwitchBindButton::Minus); ++i) {
        const auto btn = static_cast<SwitchBindButton>(i);
        const char* nm = switchBindButtonName(btn);
        assert(nm != nullptr && nm[0] != '\0');
        const auto fallback = (btn == SwitchBindButton::None)
                                  ? SwitchBindButton::A
                                  : SwitchBindButton::None;
        const auto out = parseSwitchBindButton(nm, fallback);
        assert(out == btn);
        assert(switchBindButtonDisplayName(btn) != nullptr);
    }

    // 4. Right-stick linear throttle/brake pedals
    float thr = -1.0f, brk = -1.0f;
    computeRightStickPedals(0.05f, 12, &thr, &brk);
    assert(approx(thr, 0.0f) && approx(brk, 0.0f));
    computeRightStickPedals(-0.05f, 12, &thr, &brk);
    assert(approx(thr, 0.0f) && approx(brk, 0.0f));
    computeRightStickPedals(1.0f, 12, &thr, &brk);
    assert(approx(thr, 1.0f) && approx(brk, 0.0f));
    computeRightStickPedals(-1.0f, 12, &thr, &brk);
    assert(approx(thr, 0.0f) && approx(brk, 1.0f));
    computeRightStickPedals(0.56f, 12, &thr, &brk);
    assert(approx(thr, 0.5f, 1e-3f) && approx(brk, 0.0f));
    computeRightStickPedals(-0.56f, 12, &thr, &brk);
    assert(approx(thr, 0.0f) && approx(brk, 0.5f, 1e-3f));

    // 5. Steering deadzone & progressive curve
    assert(approx(computeShapedAxis(0.10f, 12, 100), 0.0f));
    assert(approx(computeShapedAxis(-0.10f, 12, 100), 0.0f));
    assert(approx(computeShapedAxis(1.0f, 12, 200), 1.0f));
    assert(approx(computeShapedAxis(-1.0f, 12, 200), -1.0f));
    const float midLin = computeShapedAxis(0.56f, 12, 100);
    const float midCur = computeShapedAxis(0.56f, 12, 200);
    assert(approx(midLin, 0.5f, 1e-3f));
    assert(approx(midCur, 0.25f, 1e-3f)); // 0.5^2 = 0.25 softer center!
    assert(approx(computeShapedAxis(-0.56f, 12, 200), -0.25f, 1e-3f));

    // 6. Joy-Con Wheel horizontal gyro orientation remapping + steering check
    // Upright level right-tilt: rawAx = +0.5, rawAy = -0.866 -> steer > 0
    const GyroSteerInput gUp =
        mapGyroForOrientation(0.5f, -0.866f, 0.0f, 0.1f,
                              JoyConWheelOrientation::Upright);
    assert(approx(gUp.accelX, 0.5f) && approx(gUp.accelY, -0.866f));
    const float sUp = computeGyroSteering(gUp, 100, 4, false);
    assert(sUp > 0.5f);

    // HorizontalLeft (90 deg CCW): right-tilt puts gravity on -rawAy & -rawAx
    // => rawAx = -0.866, rawAy = -0.5 -> wheel accelX = +0.5, accelY = -0.866
    const GyroSteerInput gLeft =
        mapGyroForOrientation(-0.866f, -0.5f, 0.0f, 0.1f,
                              JoyConWheelOrientation::HorizontalLeft);
    assert(approx(gLeft.accelX, 0.5f) && approx(gLeft.accelY, -0.866f));
    assert(approx(computeGyroSteering(gLeft, 100, 4, false), sUp));

    // HorizontalRight (90 deg CW): right-tilt puts gravity on +rawAy & +rawAx
    // => rawAx = +0.866, rawAy = +0.5 -> wheel accelX = +0.5, accelY = -0.866
    const GyroSteerInput gRight =
        mapGyroForOrientation(0.866f, 0.5f, 0.0f, 0.1f,
                              JoyConWheelOrientation::HorizontalRight);
    assert(approx(gRight.accelX, 0.5f) && approx(gRight.accelY, -0.866f));
    assert(approx(computeGyroSteering(gRight, 100, 4, false), sUp));

    // 7. Reward multiplier normalization, stepping & bonus calculation
    assert(normalizeRewardMultiplier(0) == 1);
    assert(normalizeRewardMultiplier(1) == 1);
    assert(normalizeRewardMultiplier(3) == 2);
    assert(normalizeRewardMultiplier(4) == 5);
    assert(normalizeRewardMultiplier(20) == 20);
    assert(normalizeRewardMultiplier(999) == 100);
    assert(stepRewardMultiplier(1, +1) == 2);
    assert(stepRewardMultiplier(2, +1) == 5);
    assert(stepRewardMultiplier(10, +1) == 20);
    assert(stepRewardMultiplier(100, +1) == 1);
    assert(stepRewardMultiplier(1, -1) == 100);

    assert(rr3::currency::computeRewardBonus(1000, 1, 500000, 10000000) == 0);
    assert(rr3::currency::computeRewardBonus(1000, 20, 500000, 10000000) == 19000);
    assert(rr3::currency::computeRewardBonus(-500, 20, 500000, 10000000) == 0);
    assert(rr3::currency::computeRewardBonus(0, 20, 500000, 10000000) == 0);
    assert(rr3::currency::computeRewardBonus(600000, 20, 500000, 10000000) == 0); // > single-tick sanity cap
    assert(rr3::currency::computeRewardBonus(400000, 100, 500000, 10000000) == 10000000); // capped cleanly

    // 8. Money control parser Tab 2 (controls)
    rr3::currency::MoneyConfig req{};
    rr3::currency::parseMoneyConfigText("open_overlay=1\noverlay_tab=controls\n", req);
    assert(req.openOverlay == true);
    assert(req.overlayTab == 2);
    rr3::currency::MoneyConfig req2{};
    rr3::currency::parseMoneyConfigText("overlay_tab=2\n", req2);
    assert(req2.overlayTab == 2);

    // 9. Recording duration presets, timestamp auto-calibration, Annex-B & MKV muxer
    assert(rr3::recorder::normalizeRecordDurationSec(0) == 0);
    assert(rr3::recorder::normalizeRecordDurationSec(-10) == 0);
    assert(rr3::recorder::normalizeRecordDurationSec(60) == 60);
    assert(rr3::recorder::normalizeRecordDurationSec(170) == 180);
    assert(rr3::recorder::normalizeRecordDurationSec(999) == 600);
    assert(rr3::recorder::stepRecordDurationSec(60, +1) == 180);
    assert(rr3::recorder::stepRecordDurationSec(600, +1) == 0);
    assert(rr3::recorder::stepRecordDurationSec(0, +1) == 60);
    assert(rr3::recorder::stepRecordDurationSec(60, -1) == 0);

    // 4096 bytes of 48kHz stereo 16-bit PCM = 21.3333 ms
    assert(rr3::recorder::detectTimestampDivisorToMs(21333ULL, 4096u) == 1000ULL);
    assert(rr3::recorder::detectTimestampDivisorToMs(21333333ULL, 4096u) == 1000000ULL);
    assert(rr3::recorder::detectTimestampDivisorToMs(409600ULL, 4096u) == 19200ULL);

    // Synthetic H.264 Annex-B keyframe (SPS + PPS + IDR) + P-frame + PCM audio -> MKV
    const uint8_t keyframe[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F, 0xDA, 0x01, 0x40, 0x16, 0xEC, 0x04, 0x40,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80,
        0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xA0, 0x11, 0x22, 0x33, 0x44
    };
    const uint8_t pframe[] = {
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22, 0x33, 0x44, 0x55
    };
    const auto nals = rr3::recorder::parseAnnexBNals(keyframe, sizeof(keyframe));
    assert(nals.size() == 3);
    assert(nals[0].nalType == 7 && nals[1].nalType == 8 && nals[2].nalType == 5);
    const auto avcc = rr3::recorder::buildAvcC(nals[0].data, nals[0].size,
                                               nals[1].data, nals[1].size);
    assert(avcc.size() == 11u + nals[0].size + nals[1].size);
    assert(avcc[0] == 0x01 && avcc[1] == 0x42 && avcc[4] == 0xFF && avcc[5] == 0xE1);

    const char* mkvPath = "rr3_unit_test.mkv";
    {
        rr3::recorder::MkvStreamMuxer mux;
        assert(mux.open(mkvPath, 1280, 720, 30, 48000, 2));
        // P-frame before first keyframe must be skipped cleanly
        assert(mux.writeVideoFrame(pframe, sizeof(pframe), 1000ULL));
        assert(!mux.hasStarted() && mux.videoFrames() == 0);
        // Keyframe initializes header + cluster 0 at t=0ms
        assert(mux.writeVideoFrame(keyframe, sizeof(keyframe), 2000ULL));
        assert(mux.hasStarted() && mux.videoFrames() == 1);
        uint8_t pcm[4096]{};
        assert(mux.writeAudioChunk(pcm, sizeof(pcm), 2021ULL));
        assert(mux.writeVideoFrame(pframe, sizeof(pframe), 2033ULL));
        assert(mux.writeVideoFrame(keyframe, sizeof(keyframe), 3000ULL));
        assert(mux.videoFrames() == 3);
        assert(mux.audioChunks() == 1);
        assert(mux.elapsedMs() == 1000ULL);
        assert(mux.bytesWritten() > 4200ULL);
        mux.close();
    }
    std::FILE* mf = std::fopen(mkvPath, "rb");
    assert(mf != nullptr);
    std::fseek(mf, 0, SEEK_END);
    const long msz = std::ftell(mf);
    std::fseek(mf, 0, SEEK_SET);
    assert(msz > 4200);
    std::vector<uint8_t> mbytes(static_cast<size_t>(msz));
    assert(std::fread(mbytes.data(), 1, mbytes.size(), mf) == mbytes.size());
    std::fclose(mf);
    // Verify EBML header magic, matroska DocType, video & audio CodecIDs, Cluster ID
    assert(mbytes[0] == 0x1A && mbytes[1] == 0x45 && mbytes[2] == 0xDF && mbytes[3] == 0xA3);
    auto hasSeq = [&](const char* needle) -> bool {
        const size_t nlen = std::strlen(needle);
        for (size_t i = 0; i + nlen <= mbytes.size(); ++i) {
            if (std::memcmp(mbytes.data() + i, needle, nlen) == 0) return true;
        }
        return false;
    };
    assert(hasSeq("matroska"));
    assert(hasSeq("V_MPEG4/ISO/AVC"));
    assert(hasSeq("A_PCM/INT/LIT"));
    std::remove(mkvPath);

    std::puts("OK: all v0.28.0 C++ unit checks passed");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="rr3-v028-test-", ignore_cleanup_errors=True) as tmp:
            src_path = Path(tmp) / "test_v028.cpp"
            bin_path = Path(tmp) / "test_v028.exe"
            src_path.write_text(cpp_src, encoding="utf-8")
            cmd = [
                cxx,
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{REPO / 'native-switch' / 'include'}",
                str(src_path),
                "-o",
                str(bin_path),
            ]
            comp = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(comp.returncode, 0, f"Compile failed:\n{comp.stdout}\n{comp.stderr}")
            run = subprocess.run([str(bin_path)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("OK: all v028" if False else "OK: all v0.28.0 C++ unit checks passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
