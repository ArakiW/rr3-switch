#!/usr/bin/env python3
"""Host C++ & binary contract tests for curated RealRacingArchive 14.0.1 (260815) pre-seal patches."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
NATIVE = REPO / "native-switch"
PATCH_HPP = NATIVE / "include" / "rr3" / "rra_260815_patches.hpp"
LINKER_CPP = NATIVE / "source" / "multi_dso_linker.cpp"
ROMFS_SO = NATIVE / "romfs" / "libRealRacing3.so"

HOST_TEST_CPP = r"""
#include "rr3/rra_260815_patches.hpp"
#include "rr3/switch_platform.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

using namespace rr3::rra260815;

namespace {

bool overlaps(uint64_t a0, size_t alen, uint64_t b0, size_t blen) {
    return !(a0 + alen <= b0 || b0 + blen <= a0);
}

}  // namespace

int main(int argc, char** argv) {
    assert(kPatchCount == 49);

    // Existing Switch pre-seal patch VAs that MUST NOT overlap with rra260815
    struct Range { uint64_t va; size_t size; };
    const Range kSwitchRanges[] = {
        {0x00DA2A68ULL, 4},  // TimeTrial leaderboard guard
        {0x009B9ECCULL, 8},  // TimeTrial zero self-heal
        {0x00C65508ULL, 4},  // Car::Load m_ExpiryTime clear
    };
    // Explicitly excluded 260815 ranges (time machine, build-id, bot names, mtTextureGL)
    const Range kExcludedRanges[] = {
        {0x000002E0ULL, 16},
        {0x00411018ULL, 8},
        {0x0043AFA6ULL, 10},
        {0x012B3064ULL, 4},
        {0x01416410ULL, 340},
        {0x01486CC0ULL, 4},
        {0x01486D1CULL, 4},
        {0x01BA9DECULL, 20},
        {0x01CEF180ULL, 12},
        {0x01CEF8BCULL, 120},
    };

    bool sawCave = false;
    bool sawLensFlare = false;
    bool sawVinylCap = false;
    bool sawNullMesh = false;
    size_t alwaysOnCount = 0;
    size_t gatedUnlockCount = 0;

    for (size_t i = 0; i < kPatchCount; ++i) {
        const BinaryPatch& p = kPatches[i];
        assert(p.size > 0);
        assert(p.patched != nullptr);
        assert(p.name != nullptr && p.name[0] != '\0');
        if (p.requiresUnlockAll) ++gatedUnlockCount;
        else ++alwaysOnCount;
        // Must stay strictly inside PT_LOAD[0] (0x0..0x1e19ae0)
        assert(p.va + p.size <= 0x01E19AE0ULL);
        for (const Range& r : kSwitchRanges) {
            assert(!overlaps(p.va, p.size, r.va, r.size));
        }
        for (const Range& r : kExcludedRanges) {
            assert(!overlaps(p.va, p.size, r.va, r.size));
        }
        for (size_t j = 0; j < i; ++j) {
            assert(!overlaps(p.va, p.size, kPatches[j].va, kPatches[j].size));
        }
        if (std::strcmp(p.name, "rra_code_cave_260815") == 0) { sawCave = true; assert(!p.requiresUnlockAll); }
        if (std::strcmp(p.name, "native_lens_flare_enable") == 0) { sawLensFlare = true; assert(!p.requiresUnlockAll); }
        if (std::strcmp(p.name, "vinyl_layer_cap_50_to_2333") == 0) { sawVinylCap = true; assert(!p.requiresUnlockAll); }
        if (std::strcmp(p.name, "racer_manager_null_mesh_guard") == 0) { sawNullMesh = true; assert(!p.requiresUnlockAll); }
        if (std::strcmp(p.name, "store_purchase_direct_grant") == 0) assert(!p.requiresUnlockAll);
        if (std::strcmp(p.name, "career_event_pr_zero") == 0) assert(p.requiresUnlockAll);
        if (std::strcmp(p.name, "car_custom_flag_paint") == 0) assert(p.requiresUnlockAll);
    }
    assert(sawCave && sawLensFlare && sawVinylCap && sawNullMesh);
    assert(alwaysOnCount == 20 && gatedUnlockCount == 29);

    // Default SwitchSettings must preserve linear career progression (unlockAllContent == false)
    rr3::platform::SwitchSettings defCfg{};
    assert(defCfg.unlockAllContent == false);
    rr3::platform::SwitchSettings onCfg = defCfg;
    rr3::platform::parseSwitchConfigLine("unlock_all=1", onCfg);
    assert(onCfg.unlockAllContent == true);
    char confBuf[2048]{};
    rr3::platform::formatSwitchConfig(onCfg, confBuf, sizeof(confBuf));
    assert(std::strstr(confBuf, "unlock_all=1\n") != nullptr);
    rr3::platform::parseSwitchConfigLine("unlock_all=0", onCfg);
    assert(onCfg.unlockAllContent == false);

    if (argc >= 2 && argv[1][0] != '\0') {
        std::ifstream ifs(argv[1], std::ios::binary);
        assert(ifs.good());
        std::vector<unsigned char> so((std::istreambuf_iterator<char>(ifs)),
                                      std::istreambuf_iterator<char>());
        assert(so.size() >= 0x01E19AE0ULL);
        for (size_t i = 0; i < kPatchCount; ++i) {
            const BinaryPatch& p = kPatches[i];
            const unsigned char* cur = so.data() + p.va;
            if (p.expected == nullptr) {
                for (size_t k = 0; k < p.size; ++k) {
                    assert(cur[k] == 0);
                }
            } else {
                assert(std::memcmp(cur, p.expected, p.size) == 0);
            }
            assert(std::memcmp(cur, p.patched, p.size) != 0);
        }
        std::printf("OK: verified all %zu rra260815 patches against romfs/libRealRacing3.so\n",
                    kPatchCount);
    } else {
        std::printf("OK: verified %zu rra260815 patch table invariants\n", kPatchCount);
    }
    return 0;
}
"""


class Rra260815PatchesContractTest(unittest.TestCase):
    def test_patch_table_and_romfs_match(self):
        build_dir = REPO / ".build"
        build_dir.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=build_dir, prefix="rra-patch-test-") as work:
            work_path = Path(work)
            driver = work_path / "test_rra.cpp"
            driver.write_text(HOST_TEST_CPP, encoding="utf-8")
            exe = work_path / ("rra_test.exe" if os.name == "nt" else "rra_test")
            cxx = os.getenv("RR3_HOST_CXX") or "g++"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{NATIVE / 'include'}",
                    str(driver),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            args = [str(exe)]
            if ROMFS_SO.is_file():
                args.append(str(ROMFS_SO))
            res = subprocess.run(args, check=True, capture_output=True, text=True, timeout=30)
            self.assertIn("OK:", res.stdout)

    def test_linker_pre_seal_wiring(self):
        self.assertTrue(PATCH_HPP.is_file())
        src = LINKER_CPP.read_text(encoding="utf-8")
        for token in (
            '#include "rr3/rra_260815_patches.hpp"',
            "rra260815::kPatchCount",
            "rra260815::kPatches",
            "requiresUnlockAll",
            "unlockAllContent",
            "rra260815-patches-applied",
            "rra260815-patch-mismatch",
        ):
            self.assertIn(token, src, f"Missing rra260815 pre-seal linker hook: {token}")
        cur_src = (NATIVE / "source" / "guest_currency.cpp").read_text(encoding="utf-8")
        self.assertIn("unlockAllContent", cur_src)
        self.assertIn("全解锁模式", cur_src)
        conf_src = (NATIVE / "card" / "rr3-switch.conf.example").read_text(encoding="utf-8")
        self.assertIn("unlock_all=0", conf_src)


if __name__ == "__main__":
    unittest.main()
