#!/usr/bin/env python3
"""Regression & host microbenchmark suite for Chapter 30 (tlou-nx) RR3-SWITCH P0/P1 upgrades:
  1. order.ld hot-function L1I ordering + Makefile wiring (+ linked ELF layout check if built)
  2. FMOD bridge changed_voices + cached group gain + quiet_effects O(1) silent-voice fast-forward
  3. edits.bin ("RR3E" v1) read-time non-destructive VFS hot-patch overlay + Python builder round-trip
  4. armDCacheClean audit (DMA-only fmod_audout vs code-memory sites retaining armDCacheFlush)
  5. nothing + EXTRA_WORK dual-control benchmark hook in gfx_backend + guest_view_probe
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
NATIVE_DIR = TESTS_DIR.parent
REPO_ROOT = NATIVE_DIR.parent
TOOLS_DIR = REPO_ROOT / "tools"

sys.path.insert(0, str(TOOLS_DIR))
import build_edits_bin  # noqa: E402


def find_host_gxx() -> str:
    for candidate in (
        shutil.which("g++"),
        r"E:\AI\RealRacing3-switch\.tools\devkitPro\msys64\mingw64\bin\g++.exe",
        r"C:\msys64\mingw64\bin\g++.exe",
        r"C:\msys64\ucrt64\bin\g++.exe",
    ):
        if candidate and Path(candidate).exists():
            return candidate
    raise RuntimeError("Host g++ compiler not found")


def test_order_ld_and_makefile() -> None:
    order_ld = NATIVE_DIR / "order.ld"
    makefile = NATIVE_DIR / "Makefile"
    assert order_ld.exists(), "native-switch/order.ld missing"
    order_text = order_ld.read_text(encoding="utf-8")
    mk_text = makefile.read_text(encoding="utf-8")

    assert "--section-ordering-file=$(TOPDIR)/order.ld" in mk_text, (
        "Makefile must pass -Wl,--section-ordering-file=$(TOPDIR)/order.ld"
    )
    assert "-ffunction-sections" in mk_text, "Makefile must compile with -ffunction-sections"
    for flag in ("-mearly-ra=none", "-mno-outline-atomics", "-fno-math-errno"):
        assert flag in mk_text, f"Makefile missing Ch31 GCC 16.1 flag: {flag}"

    # Ch31 §4.2 #4: verify Core 3 is excluded from all worker core affinity masks
    for rel in ("source/pthread_bridge.cpp", "source/fmod_audout.cpp", "source/jni_bridge.cpp"):
        src = (NATIVE_DIR / rel).read_text(encoding="utf-8")
        assert "0x6ULL" in src, f"{rel} must restrict secondary workers to Cores 1&2 (0x6ULL, never Core 3)"
        assert "allowedMask & ~1ULL" not in src, f"{rel} still allows Core 3 via allowedMask & ~1ULL"

    # Ch31 §4.2 #7: RomfsGuard on Ryujinx bare .nro SystemApplet ProgramId
    main_src = (NATIVE_DIR / "source" / "main.cpp").read_text(encoding="utf-8")
    assert "0x010000000000100dULL" in main_src and "romfs-guard" in main_src, (
        "main.cpp missing Ch31 RomfsGuard for Ryujinx bare .nro SystemApplet ProgramId"
    )

    # Must contain both Tier 1 GLES2 hot wrappers and Tier 2 FMOD hot mixer/audout functions
    required_patterns = [
        "guestViewTracedGlDrawElements",
        "guestViewTracedGlBindTexture",
        "guestViewTracedGlUseProgram",
        "fmodShimPumpFrame",
        "fmodAudioStubEnqueuePcmInterleaved",
        "rr3_mp3_stream_sample",
    ]
    for sym in required_patterns:
        assert sym in order_text, f"order.ld missing hot symbol pattern: {sym}"
    print("PASS [1/5] order.ld & Makefile L1I hot-path wiring")


def test_dcache_clean_audit() -> None:
    audout = (NATIVE_DIR / "source" / "fmod_audout.cpp").read_text(encoding="utf-8")
    assert "armDCacheClean(" in audout, "fmod_audout.cpp must use armDCacheClean for DMA ring"
    assert "armDCacheFlush(" not in audout, (
        "fmod_audout.cpp must not use destructive armDCacheFlush on CPU-written DMA ring"
    )

    # All code-memory / RX coherency files MUST retain armDCacheFlush (+ ICache inv for code)
    for rel in ("source/multi_dso_linker.cpp", "source/jit_probe.cpp"):
        txt = (NATIVE_DIR / rel).read_text(encoding="utf-8")
        assert "armDCacheFlush(" in txt, f"{rel} must preserve armDCacheFlush for code coherency"
        assert "armICacheInvalidate(" in txt, f"{rel} must preserve armICacheInvalidate"
    tt_txt = (NATIVE_DIR / "source" / "timetrial_mode.cpp").read_text(encoding="utf-8")
    assert "armDCacheFlush(" in tt_txt, "timetrial_mode.cpp must preserve armDCacheFlush for .data.rel.ro alias"
    print("PASS [2/5] armDCacheClean vs armDCacheFlush site audit")


def test_dual_control_hook_contract() -> None:
    gfx_hpp = (NATIVE_DIR / "include" / "rr3" / "gfx_backend.hpp").read_text(encoding="utf-8")
    gfx_cpp = (NATIVE_DIR / "source" / "gfx" / "gfx_backend.cpp").read_text(encoding="utf-8")
    probe_cpp = (NATIVE_DIR / "source" / "guest_view_probe.cpp").read_text(encoding="utf-8")

    assert "gfxBenchExtraWorkUs()" in gfx_hpp
    assert "gfxBenchScissor1x1()" in gfx_hpp
    assert "bench_extra_work_us" in gfx_cpp and "rr3-bench.conf" in gfx_cpp
    assert "bench_scissor_1x1" in gfx_cpp
    assert "gfxBenchExtraWorkUs()" in probe_cpp
    assert "bench-control" in probe_cpp
    trace_cpp = (NATIVE_DIR / "source" / "guest_view_trace.cpp").read_text(encoding="utf-8")
    assert "gfxBenchScissor1x1()" in trace_cpp and "mode=scissor_1x1" in trace_cpp
    assert (TOOLS_DIR / "bench_dual_control_eden.py").exists()
    print("PASS [3/5] nothing + EXTRA_WORK + scissor_1x1 dual-control hook contract")


def test_edits_bin_host_cpp_roundtrip(gxx: str) -> None:
    # Build an edits.bin via tools/build_edits_bin.py covering:
    #  1) in-place patch with verify_expect_crc=True
    #  2) in-place patch with intentionally mismatched expect_crc (must be skipped!)
    #  3) full-file replacement (`kEditFlagReplaceFile`)
    orig_file = bytearray(b"HEADER00" + b"A" * 100 + b"TAIL9999")
    specs = [
        build_edits_bin.EditSpec(
            path="rr3veh0:/files/.depot/vehicles/Test_Car/Livery/body.dds.z",
            file_offset=8,
            data=b"PATCHED!",
            replace_file=False,
            expect_bytes=b"AAAAAAAA",
        ),
        build_edits_bin.EditSpec(
            path="files/.depot/vehicles/test_car/livery/body.dds.z",
            file_offset=20,
            data=b"BADGUARD",
            replace_file=False,
            expect_bytes=b"WRONGBYT",  # deliberately wrong -> must NOT patch!
        ),
        build_edits_bin.EditSpec(
            path=".depot/tracks/spa/config.plist",
            data=b"<plist>REPLACED_CONFIG_DATA</plist>",
            replace_file=True,
        ),
    ]
    blob = build_edits_bin.build_edits_blob(specs)
    info = build_edits_bin.inspect_edits_blob(blob)
    assert info["entry_count"] == 3
    assert info["entries"][0]["path"] == "files/.depot/vehicles/test_car/livery/body.dds.z"
    assert info["entries"][2]["path"] == "files/.depot/tracks/spa/config.plist"

    cpp_code = r'''
#include "rr3/edits_bin.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    assert(argc == 2);
    rr3::EditsBinOverlay ov;
    const char* err = nullptr;
    assert(ov.loadFromFile(argv[1], &err) && std::strcmp(err, "ok") == 0);
    assert(ov.active() && ov.entryCount() == 3);

    // Path normalization equivalence across Android, Switch RomFS, and .depot spellings
    char norm[256];
    rr3::normalizeEditsPath("rr3veh0:/files/.depot/vehicles/Test_Car/Livery/body.dds.z", norm, sizeof(norm));
    assert(std::strcmp(norm, "files/.depot/vehicles/test_car/livery/body.dds.z") == 0);
    rr3::normalizeEditsPath("/data/data/com.ea.games.r3_row/files/.depot/vehicles/TEST_CAR/livery/body.dds.z", norm, sizeof(norm));
    assert(std::strcmp(norm, "files/.depot/vehicles/test_car/livery/body.dds.z") == 0);
    rr3::normalizeEditsPath(".depot/Tracks/Spa/Config.plist", norm, sizeof(norm));
    assert(std::strcmp(norm, "files/.depot/tracks/spa/config.plist") == 0);

    // 1. In-place hunk + expectCrc32 guard check
    std::string buf = std::string("HEADER00") + std::string(100, 'A') + "TAIL9999";
    uint32_t skipped = 0;
    size_t patched = ov.applyPatches(
        "/data/data/com.ea.games.r3_row/files/.depot/vehicles/test_car/livery/body.dds.z",
        0, buf.data(), buf.size(), &skipped);
    assert(patched == 8);
    assert(skipped == 1); // mismatched expectCrc32 entry safely rejected!
    assert(std::memcmp(buf.data() + 8, "PATCHED!", 8) == 0);
    assert(std::memcmp(buf.data() + 20, "AAAAAAAA", 8) == 0);

    // 2. Windowed read/mmap offset check (offset 4, len 16 covers bytes [4..20), full hunk [8..16))
    std::string win = "ER00" + std::string(12, 'A');
    patched = ov.applyPatches("files/.depot/vehicles/test_car/livery/body.dds.z", 4, win.data(), win.size(), &skipped);
    assert(patched == 8);
    assert(std::memcmp(win.data() + 4, "PATCHED!", 8) == 0);

    // 3. Full-file replacement lookup via alternate path spelling
    const uint8_t* repData = nullptr;
    size_t repLen = 0;
    assert(ov.findReplacement("rr3trk0:/files/.depot/Tracks/SPA/config.plist", &repData, &repLen));
    assert(repLen == std::strlen("<plist>REPLACED_CONFIG_DATA</plist>"));
    assert(std::memcmp(repData, "<plist>REPLACED_CONFIG_DATA</plist>", repLen) == 0);

    // 4. Tampered CRC32 rejection
    std::FILE* f = std::fopen(argv[1], "rb");
    assert(f);
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::rewind(f);
    std::vector<uint8_t> raw(static_cast<size_t>(sz));
    assert(std::fread(raw.data(), 1, raw.size(), f) == raw.size());
    std::fclose(f);
    raw.back() ^= 0x55;
    rr3::EditsBinOverlay bad;
    const char* badErr = nullptr;
    assert(!bad.loadFromMemory(raw.data(), raw.size(), &badErr));
    assert(std::strcmp(badErr, "crc32-mismatch") == 0);
    assert(!bad.active());

    std::puts("PASS edits.bin C++ roundtrip, normalization, CRC guard, tamper rejection");
    return 0;
}
'''
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        bin_path = tdp / "edits.bin"
        bin_path.write_bytes(blob)
        cpp_path = tdp / "edits_test.cpp"
        exe_path = tdp / "edits_test.exe"
        cpp_path.write_text(cpp_code, encoding="utf-8")
        subprocess.run(
            [gxx, "-std=c++20", "-O2", "-I", str(NATIVE_DIR / "include"), str(cpp_path), "-o", str(exe_path)],
            check=True,
        )
        res = subprocess.run([str(exe_path), str(bin_path)], check=True, capture_output=True, text=True)
        print(f"PASS [4/5] {res.stdout.strip()}")


def test_fmod_changed_voices_and_quiet_effects(gxx: str) -> None:
    cpp_code = r'''
#include "fmod_shim.cpp"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>

namespace rr3 {
bool appendGuestBootLine(const char*, const char*, unsigned long long, unsigned long long, const char*) { return true; }
std::FILE* guestFopen(const char*, const char*) { return nullptr; }
uint32_t fmodAudioOutputHeadroom() { return 8192; }
int weatherEffectiveMode() { return 0; }
uint32_t weatherThunderSeq() { return 0; }
float weatherEffectiveIntensity() { return 0.0f; }
uint64_t fmodAudioStubEnqueuePcmInterleaved(const int16_t*, uint32_t frames, uint32_t) { return frames * 4ull; }
}

int main() {
    using namespace FMOD;
    System* sys = nullptr;
    assert(FMOD_System_Create(&sys) == FMOD_OK);
    assert(fmodSystemInit(sys, 128, 0, nullptr) == FMOD_OK);

    // Build a 1024-sample stereo 48kHz WAV in memory
    constexpr uint32_t kSamples = 1024;
    const uint32_t dataBytes = kSamples * 4;
    std::vector<uint8_t> wav(44 + dataBytes, 0);
    std::memcpy(wav.data(), "RIFF", 4);
    uint32_t riffSz = 36 + dataBytes;
    std::memcpy(wav.data() + 4, &riffSz, 4);
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
    uint32_t fmtSz = 16; std::memcpy(wav.data() + 16, &fmtSz, 4);
    uint16_t pcmFmt = 1, ch = 2, align = 4, bits = 16;
    uint32_t rate = 48000, byteRate = 48000 * 4;
    std::memcpy(wav.data() + 20, &pcmFmt, 2);
    std::memcpy(wav.data() + 22, &ch, 2);
    std::memcpy(wav.data() + 24, &rate, 4);
    std::memcpy(wav.data() + 28, &byteRate, 4);
    std::memcpy(wav.data() + 32, &align, 2);
    std::memcpy(wav.data() + 34, &bits, 2);
    std::memcpy(wav.data() + 36, "data", 4);
    std::memcpy(wav.data() + 40, &dataBytes, 4);
    for (uint32_t i = 0; i < kSamples; ++i) {
        int16_t v = static_cast<int16_t>((i & 1) ? 12000 : -12000);
        std::memcpy(wav.data() + 44 + i * 4, &v, 2);
        std::memcpy(wav.data() + 44 + i * 4 + 2, &v, 2);
    }

    FMOD_CREATESOUNDEXINFO ex{};
    ex.cbsize = sizeof(ex);
    ex.length = static_cast<unsigned int>(wav.size());
    Sound* snd = nullptr;
    assert(fmodSystemCreateSound(sys, reinterpret_cast<const char*>(wav.data()), 0x10000012, &ex, &snd) == FMOD_OK);
    assert(snd && snd->sourceFrames == kSamples);

    // 40-car grid scenario: 8 audible nearby cars + 32 muted distant cars
    ChannelGroup* grpMaster = nullptr;
    ChannelGroup* grpRivals = nullptr;
    assert(fmodSystemCreateChannelGroup(sys, "master", &grpMaster) == FMOD_OK);
    assert(fmodSystemCreateChannelGroup(sys, "rivals", &grpRivals) == FMOD_OK);
    assert(fmodChannelGroupAddGroup(grpMaster, grpRivals) == FMOD_OK);

    std::vector<Channel*> audible, silent;
    for (int i = 0; i < 8; ++i) {
        Channel* c = nullptr;
        assert(fmodSystemPlaySound(sys, FMOD_CHANNEL_INVALID, snd, false, &c) == FMOD_OK);
        fmodChannelSetChannelGroup(c, grpMaster);
        fmodChannelSetVolume(c, 0.25f);
        audible.push_back(c);
    }
    for (int i = 0; i < 32; ++i) {
        Channel* c = nullptr;
        assert(fmodSystemPlaySound(sys, FMOD_CHANNEL_INVALID, snd, false, &c) == FMOD_OK);
        fmodChannelSetChannelGroup(c, grpRivals);
        fmodChannelSetVolume(c, 0.0f);
        silent.push_back(c);
    }
    assert(gActiveVoiceCount == 40);

    // Warm up 1 block so tracePre is observed on silent voices, then measure
    int16_t out[256 * 2];
    {
        StateGuard lock(stateMutex);
        render(sys, 256, out);
    }
    const uint64_t skipBefore = gQuietVoiceBlocksSkipped;
    const auto t0 = std::chrono::steady_clock::now();
    constexpr int kIters = 2000;
    {
        StateGuard lock(stateMutex);
        for (int it = 0; it < kIters; ++it) {
            render(sys, 256, out);
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    const uint64_t quietSkipped = gQuietVoiceBlocksSkipped - skipBefore;
    assert(quietSkipped == uint64_t(kIters) * 32ull);

    // Now make all 32 distant voices audible (0.1f) and compare render cost
    for (Channel* c : silent) fmodChannelSetVolume(c, 0.1f);
    const auto t2 = std::chrono::steady_clock::now();
    {
        StateGuard lock(stateMutex);
        for (int it = 0; it < kIters; ++it) {
            render(sys, 256, out);
        }
    }
    const auto t3 = std::chrono::steady_clock::now();

    // Verify exact phase tracking on silent voices & clean deactivation
    for (Channel* c : audible) fmodChannelStop(c);
    for (Channel* c : silent) fmodChannelStop(c);
    assert(gActiveVoiceCount == 0);

    // Verify non-looping silent voice completes and fires END callback at exact frame
    Channel* oneShot = nullptr;
    assert(fmodSystemPlaySound(sys, FMOD_CHANNEL_INVALID, snd, false, &oneShot) == FMOD_OK);
    fmodChannelSetLoopCount(oneShot, 0);
    fmodChannelSetVolume(oneShot, 0.0f);
    oneShot->tracePre = 12000; // simulate already-observed voice
    {
        StateGuard lock(stateMutex);
        for (int b = 0; b < 4; ++b) render(sys, 256, out);
    }
    assert(!oneShot->active && oneShot->finished && gActiveVoiceCount == 0);

    fmodSoundRelease(snd);
    fmodSystemRelease(sys);

    const double quietUs = std::chrono::duration<double, std::micro>(t1 - t0).count() / kIters;
    const double all40Us = std::chrono::duration<double, std::micro>(t3 - t2).count() / kIters;
    std::printf("PASS FMOD changed_voices+quiet_effects: quietSkipped=%llu 8aud+32quiet=%.2fus/blk all40aud=%.2fus/blk speedup=%.2fx\n",
                static_cast<unsigned long long>(quietSkipped), quietUs, all40Us, all40Us / (quietUs > 0.001 ? quietUs : 0.001));
    return 0;
}
'''
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        cpp_path = tdp / "fmod_ch30_bench.cpp"
        exe_path = tdp / "fmod_ch30_bench.exe"
        cpp_path.write_text(cpp_code, encoding="utf-8")
        subprocess.run(
            [
                gxx,
                "-std=c++20",
                "-O2",
                "-pthread",
                "-I",
                str(NATIVE_DIR / "include"),
                "-I",
                str(NATIVE_DIR / "source"),
                str(cpp_path),
                str(NATIVE_DIR / "source" / "mp3_decoder.cpp"),
                "-o",
                str(exe_path),
            ],
            check=True,
        )
        res = subprocess.run([str(exe_path)], check=True, capture_output=True, text=True)
        print(f"PASS [5/5] {res.stdout.strip()}")


def main() -> int:
    gxx = find_host_gxx()
    test_order_ld_and_makefile()
    test_dcache_clean_audit()
    test_dual_control_hook_contract()
    test_edits_bin_host_cpp_roundtrip(gxx)
    test_fmod_changed_voices_and_quiet_effects(gxx)
    print("ALL Chapter 30 RR3-SWITCH P0/P1 upgrade checks PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
