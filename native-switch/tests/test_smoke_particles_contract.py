#!/usr/bin/env python3
"""Host C++ unit & source/binary contract tests for v0.28.3 smoke & particle enhancement."""

from pathlib import Path
import os
import re
import struct
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
NATIVE = REPO / "native-switch"
MAIN_SO = NATIVE / "romfs" / "libRealRacing3.so"
CORE_ROMFS = REPO / "reference" / "rr3-native-rehost-original-containers" / "data" / "core.romfs"
PARTICLES_HPP = NATIVE / "include" / "rr3" / "guest_particles.hpp"
PARTICLES_CPP = NATIVE / "source" / "guest_particles.cpp"
FS_CPP = NATIVE / "source" / "guest_filesystem.cpp"
CURRENCY_CPP = NATIVE / "source" / "guest_currency.cpp"
CONF_EXAMPLE = NATIVE / "card" / "rr3-switch.conf.example"


def extract_romfs_file(romfs_path: Path, target_rel: str) -> bytes:
    """Minimal Nintendo Switch RomFS (IVFC/RomFS header v0x50) file extractor."""
    target_parts = [p for p in target_rel.strip("/").split("/") if p]
    with romfs_path.open("rb") as f:
        hdr = f.read(0x50)
        (
            hdr_len,
            _dir_hash_off,
            _dir_hash_sz,
            dir_meta_off,
            dir_meta_sz,
            _file_hash_off,
            _file_hash_sz,
            file_meta_off,
            file_meta_sz,
            data_off,
        ) = struct.unpack("<10Q", hdr)
        if hdr_len != 0x50:
            raise ValueError(f"Unexpected RomFS header length: {hdr_len:#x}")
        f.seek(dir_meta_off)
        dir_meta = f.read(dir_meta_sz)
        f.seek(file_meta_off)
        file_meta = f.read(file_meta_sz)

        def read_dir(off: int):
            parent, sibling, child_dir, child_file, _hash_sib, name_len = struct.unpack_from(
                "<6I", dir_meta, off
            )
            name = dir_meta[off + 24 : off + 24 + name_len].decode("utf-8")
            return parent, sibling, child_dir, child_file, name

        def read_file(off: int):
            parent, sibling, f_off, f_sz, _hash_sib, name_len = struct.unpack_from(
                "<2I2Q2I", file_meta, off
            )
            name = file_meta[off + 32 : off + 32 + name_len].decode("utf-8")
            return parent, sibling, f_off, f_sz, name

        cur_dir = 0
        for part in target_parts[:-1]:
            _, _, child, _, _ = read_dir(cur_dir)
            found = None
            while child != 0xFFFFFFFF:
                _, sib, _, _, name = read_dir(child)
                if name == part:
                    found = child
                    break
                child = sib
            if found is None:
                raise FileNotFoundError(f"Directory {part!r} not found in {romfs_path}")
            cur_dir = found

        _, _, _, child_file, _ = read_dir(cur_dir)
        want = target_parts[-1]
        while child_file != 0xFFFFFFFF:
            _, sib, f_off, f_sz, name = read_file(child_file)
            if name == want:
                f.seek(data_off + f_off)
                return f.read(f_sz)
            child_file = sib
        raise FileNotFoundError(f"File {target_rel!r} not found in {romfs_path}")


HOST_TEST_CPP = r"""
#include "rr3/guest_particles.hpp"
#include "rr3/switch_platform.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace rr3::particles;
using namespace rr3::platform;

namespace {

struct PropView {
    uint32_t hash;
    std::string val;
};
struct TableView {
    std::vector<PropView> props;
    const std::string* find(uint32_t h) const {
        for (const auto& p : props) {
            if (p.hash == h) return &p.val;
        }
        return nullptr;
    }
};

void writeU32(std::vector<uint8_t>& out, uint32_t v) {
    const size_t pos = out.size();
    out.resize(pos + 4);
    std::memcpy(out.data() + pos, &v, 4);
}

bool readU32(const std::vector<uint8_t>& buf, size_t& off, uint32_t& out) {
    if (off + 4 > buf.size()) return false;
    std::memcpy(&out, buf.data() + off, 4);
    off += 4;
    return true;
}

bool parseBin(const std::vector<uint8_t>& buf, uint32_t& ver,
              std::vector<TableView>& emitters,
              std::vector<TableView>& appearances) {
    size_t off = 0;
    if (!readU32(buf, off, ver)) return false;
    auto readList = [&](std::vector<TableView>& dst) -> bool {
        uint32_t n = 0;
        if (!readU32(buf, off, n)) return false;
        dst.clear();
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t pc = 0;
            if (!readU32(buf, off, pc)) return false;
            TableView t;
            for (uint32_t p = 0; p < pc; ++p) {
                uint32_t h = 0, sl = 0;
                if (!readU32(buf, off, h) || !readU32(buf, off, sl) ||
                    off + sl > buf.size()) {
                    return false;
                }
                std::string s(reinterpret_cast<const char*>(buf.data() + off), sl);
                off += sl;
                t.props.push_back({h, std::move(s)});
            }
            dst.push_back(std::move(t));
        }
        return true;
    };
    return readList(emitters) && readList(appearances) && off == buf.size();
}

const TableView* findEmitter(const std::vector<TableView>& emitters,
                             const char* name) {
    for (const auto& t : emitters) {
        const std::string* n = t.find(kHashName);
        if (n != nullptr && *n == name) return &t;
    }
    return nullptr;
}

std::vector<uint8_t> makeSyntheticParticlesBin() {
    std::vector<uint8_t> buf;
    writeU32(buf, 1u);
    auto writeTable = [&](const std::vector<std::pair<const char*, const char*>>& kvs) {
        writeU32(buf, static_cast<uint32_t>(kvs.size()));
        for (const auto& kv : kvs) {
            writeU32(buf, hashParticleKey(kv.first));
            const uint32_t sl = static_cast<uint32_t>(std::strlen(kv.second));
            writeU32(buf, sl);
            buf.insert(buf.end(), kv.second, kv.second + sl);
        }
    };
    writeU32(buf, 4u);  // 4 emitters
    writeTable({
        {"Name", "smoke_fast"},
        {"Appearance", "smoke"},
        {"Spawn_Rate_Min", "25"},
        {"Spawn_Rate_Max", "35"},
        {"Life_Min", "1800"},
        {"Scale_Start_Min", "12,12"},
        {"Scale_Start_Max", "16,16"},
        {"Scale_End_Min", "90,90"},
        {"Scale_End_Max", "110,110"},
        {"Alpha_Start_Min", "0.50"},
        {"Alpha_Start_Max", "0.70"},
        {"Alpha_Exponent", "-8"},
        {"Magnetism_Start", "30"},
        {"Magnetism_End", "10"},
        {"Magnetism_End_Time", "3200"},
    });
    writeTable({
        {"Name", "smoke_fast_front"},
        {"Appearance", "smoke"},
        {"Spawn_Rate_Min", "20"},
        {"Spawn_Rate_Max", "30"},
        {"Life_Min", "100"},
        {"Scale_Start_Min", "8,8"},
        {"Scale_Start_Max", "10,10"},
        {"Scale_End_Min", "30,30"},
        {"Scale_End_Max", "35,35"},
        {"Alpha_Start_Min", "0.50"},
        {"Alpha_Start_Max", "0.60"},
        {"Alpha_Exponent", "-8"},
    });
    writeTable({
        {"Name", "exhaust_race"},
        {"Appearance", "smoke"},
        {"Spawn_Rate_Min", "8"},
        {"Spawn_Rate_Max", "12"},
        {"Scale_Start_Min", "2,2"},
        {"Scale_Start_Max", "3,3"},
        {"Scale_End_Min", "8,8"},
        {"Scale_End_Max", "10,10"},
        {"Alpha_Start_Min", "0.18"},
        {"Alpha_Start_Max", "0.28"},
        {"Alpha_Exponent", "-3"},
    });
    writeTable({
        {"Name", "sparks"},
        {"Appearance", "spark"},
        {"Spawn_Rate_Min", "30"},
        {"Spawn_Rate_Max", "40"},
        {"Life_Min", "400"},
        {"Alpha_Exponent", "-2"},
    });
    writeU32(buf, 2u);  // 2 appearances
    writeTable({{"Name", "smoke"}});
    writeTable({{"Name", "smoke_thick"}});
    return buf;
}

void verifyDataset(const std::vector<uint8_t>& raw, bool isRealDepot) {
    // 1. Original: byte-for-byte passthrough
    std::vector<uint8_t> outOrig;
    PatchStats stOrig{};
    assert(buildEnhancedParticlesBin(raw.data(), raw.size(), SmokeLevel::Original,
                                     outOrig, &stOrig));
    assert(outOrig == raw);
    assert(stOrig.emittersModified == 0);
    if (isRealDepot) {
        assert(stOrig.emittersTotal == 28);
        assert(stOrig.appearancesTotal == 16);
    }

    // 2. Enhanced, Thick, DriftMax monotonic progression
    const SmokeLevel levels[3] = {SmokeLevel::Enhanced, SmokeLevel::Thick,
                                  SmokeLevel::DriftMax};
    int prevSpawn = 0;
    int prevFrontLife = 100;
    float prevAlphaExp = -8.0f;
    float prevScaleEnd = 0.0f;
    float prevAlphaStart = 0.0f;

    for (SmokeLevel lvl : levels) {
        std::vector<uint8_t> out;
        PatchStats st{};
        assert(buildEnhancedParticlesBin(raw.data(), raw.size(), lvl, out, &st));
        assert(st.emittersTotal == stOrig.emittersTotal);
        assert(st.appearancesTotal == stOrig.appearancesTotal);
        if (isRealDepot) {
            assert(st.emittersModified == 15);
        } else {
            assert(st.emittersModified == 3);
        }

        uint32_t ver = 0;
        std::vector<TableView> ems, apps;
        assert(parseBin(out, ver, ems, apps));
        assert(ver == 1u);
        assert(ems.size() == stOrig.emittersTotal);
        assert(apps.size() == stOrig.appearancesTotal);

        const TableView* sf = findEmitter(ems, "smoke_fast");
        assert(sf != nullptr);
        assert(*sf->find(kHashAppearance) == "smoke_thick");

        const int spawnMin = std::atoi(sf->find(kHashSpawnRateMin)->c_str());
        const int spawnMax = std::atoi(sf->find(kHashSpawnRateMax)->c_str());
        assert(spawnMin > prevSpawn);
        assert(spawnMax <= 68);
        prevSpawn = spawnMin;

        const float aexp = std::strtof(sf->find(kHashAlphaExponent)->c_str(), nullptr);
        assert(aexp > prevAlphaExp);
        prevAlphaExp = aexp;

        float sx = 0.0f, sy = 0.0f;
        assert(std::sscanf(sf->find(kHashScaleEndMin)->c_str(), "%f,%f", &sx, &sy) == 2);
        assert(sx > prevScaleEnd);
        prevScaleEnd = sx;

        const float astart = std::strtof(sf->find(kHashAlphaStartMin)->c_str(), nullptr);
        assert(astart >= prevAlphaStart && astart >= 0.76f && astart <= 1.0f);
        prevAlphaStart = astart;

        // Slow skid smoke starts at Alpha_Start_Min=0.4 in real particles.bin
        // and increases strictly across Enhanced -> Thick -> DriftMax.
        if (const TableView* sm = findEmitter(ems, "smoke")) {
            const float slowA = std::strtof(sm->find(kHashAlphaStartMin)->c_str(), nullptr);
            if (lvl == SmokeLevel::Enhanced) assert(slowA >= 0.75f && slowA <= 0.80f);
            if (lvl == SmokeLevel::Thick) assert(slowA >= 0.87f && slowA <= 0.90f);
            if (lvl == SmokeLevel::DriftMax) assert(slowA >= 0.95f && slowA <= 1.00f);
        }

        const TableView* sff = findEmitter(ems, "smoke_fast_front");
        assert(sff != nullptr);
        assert(*sff->find(kHashAppearance) == "smoke_thick");
        const int flife = std::atoi(sff->find(kHashLifeMin)->c_str());
        assert(flife > prevFrontLife);
        prevFrontLife = flife;

        // Non-smoke emitter must stay untouched
        const TableView* sp = findEmitter(ems, "sparks");
        if (sp != nullptr) {
            uint32_t v0 = 0;
            std::vector<TableView> ems0, apps0;
            assert(parseBin(raw, v0, ems0, apps0));
            const TableView* sp0 = findEmitter(ems0, "sparks");
            assert(sp0 != nullptr);
            assert(sp->props.size() == sp0->props.size());
            for (size_t i = 0; i < sp->props.size(); ++i) {
                assert(sp->props[i].hash == sp0->props[i].hash);
                assert(sp->props[i].val == sp0->props[i].val);
            }
        }
    }

    // 3. v0.88.0 ParticleEnvMode appearance tinting (WetRain spray + RallyGravel/RallyDirt dust)
    for (ParticleEnvMode env : {ParticleEnvMode::WetRain, ParticleEnvMode::RallyGravel, ParticleEnvMode::RallyDirt}) {
        std::vector<uint8_t> envOut;
        PatchStats envSt{};
        assert(buildEnhancedParticlesBin(raw.data(), raw.size(), SmokeLevel::Enhanced, envOut, &envSt, env));
        assert(envSt.appearancesModified >= 2u);
        uint32_t ver = 0;
        std::vector<TableView> ems, apps;
        assert(parseBin(envOut, ver, ems, apps));
        const TableView* stApp = findEmitter(apps, "smoke_thick");
        assert(stApp != nullptr);
        const std::string* cmin = stApp->find(kHashColourMin);
        const std::string* cmax = stApp->find(kHashColourMax);
        assert(cmin != nullptr && !cmin->empty());
        assert(cmax != nullptr && !cmax->empty());
        if (env == ParticleEnvMode::WetRain) {
            assert(*cmin == "0.74,0.82,0.92");
        } else if (env == ParticleEnvMode::RallyGravel) {
            assert(*cmin == "0.68,0.59,0.47");
        } else {
            assert(*cmin == "0.55,0.40,0.26");
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    // 1. Verify exact RR3 hash constants
    assert(hashParticleKey("Name") == kHashName);
    assert(hashParticleKey("Appearance") == kHashAppearance);
    assert(hashParticleKey("Spawn_Rate_Min") == kHashSpawnRateMin);
    assert(hashParticleKey("Spawn_Rate_Max") == kHashSpawnRateMax);
    assert(hashParticleKey("Life_Min") == kHashLifeMin);
    assert(hashParticleKey("Life_Max") == kHashLifeMax);
    assert(hashParticleKey("Scale_Start_Min") == kHashScaleStartMin);
    assert(hashParticleKey("Scale_Start_Max") == kHashScaleStartMax);
    assert(hashParticleKey("Scale_End_Min") == kHashScaleEndMin);
    assert(hashParticleKey("Scale_End_Max") == kHashScaleEndMax);
    assert(hashParticleKey("Scale_Exponent") == kHashScaleExponent);
    assert(hashParticleKey("Alpha_Start_Min") == kHashAlphaStartMin);
    assert(hashParticleKey("Alpha_Start_Max") == kHashAlphaStartMax);
    assert(hashParticleKey("Alpha_Exponent") == kHashAlphaExponent);
    assert(hashParticleKey("Magnetism_Start") == kHashMagnetismStart);
    assert(hashParticleKey("Magnetism_End") == kHashMagnetismEnd);
    assert(hashParticleKey("Magnetism_End_Time") == kHashMagnetismEndTime);
    assert(hashParticleKey("Colour_Min") == kHashColourMin);
    assert(hashParticleKey("Colour_Max") == kHashColourMax);

    // 2. Verify SwitchSettings smoke_effect defaults, aliases, and format round-trip
    SwitchSettings def{};
    assert(def.smokeLevel == SmokeLevel::Enhanced);
    assert(parseSmokeLevel("original") == SmokeLevel::Original);
    assert(parseSmokeLevel("stock") == SmokeLevel::Original);
    assert(parseSmokeLevel("0") == SmokeLevel::Original);
    assert(parseSmokeLevel("enhanced") == SmokeLevel::Enhanced);
    assert(parseSmokeLevel("thick") == SmokeLevel::Thick);
    assert(parseSmokeLevel("heavy") == SmokeLevel::Thick);
    assert(parseSmokeLevel("max") == SmokeLevel::DriftMax);
    assert(parseSmokeLevel("drift_max") == SmokeLevel::DriftMax);
    assert(parseSmokeLevel("ultra") == SmokeLevel::DriftMax);
    assert(parseSmokeLevel("3") == SmokeLevel::DriftMax);

    const SmokeLevel allLevels[4] = {SmokeLevel::Original, SmokeLevel::Enhanced,
                                     SmokeLevel::Thick, SmokeLevel::DriftMax};
    for (SmokeLevel lvl : allLevels) {
        SwitchSettings s{};
        s.smokeLevel = lvl;
        char buf[1536]{};
        const size_t n = formatSwitchConfig(s, buf, sizeof(buf));
        assert(n > 0);
        SwitchSettings rt{};
        rt.smokeLevel = (lvl == SmokeLevel::Original) ? SmokeLevel::DriftMax
                                                      : SmokeLevel::Original;
        const char* p = buf;
        while (*p != '\0') {
            const char* nl = std::strchr(p, '\n');
            std::string line = nl ? std::string(p, nl - p) : std::string(p);
            parseSwitchConfigLine(line.c_str(), rt);
            if (!nl) break;
            p = nl + 1;
        }
        assert(rt.smokeLevel == lvl);
    }

    // 3. Reject malformed inputs safely
    std::vector<uint8_t> out;
    assert(!buildEnhancedParticlesBin(nullptr, 0, SmokeLevel::Enhanced, out));
    const uint8_t badVer[12] = {2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    assert(!buildEnhancedParticlesBin(badVer, sizeof(badVer), SmokeLevel::Enhanced, out));
    const uint8_t trunc[8] = {1, 0, 0, 0, 1, 0, 0, 0};
    assert(!buildEnhancedParticlesBin(trunc, sizeof(trunc), SmokeLevel::Enhanced, out));

    // 4. Synthetic fixture verification
    verifyDataset(makeSyntheticParticlesBin(), false);

    // 5. Real particles.bin verification (when passed as argv[1])
    if (argc >= 2 && argv[1][0] != '\0') {
        std::FILE* fp = std::fopen(argv[1], "rb");
        assert(fp != nullptr);
        std::fseek(fp, 0, SEEK_END);
        const long sz = std::ftell(fp);
        assert(sz > 0);
        std::fseek(fp, 0, SEEK_SET);
        std::vector<uint8_t> realRaw(static_cast<size_t>(sz));
        assert(std::fread(realRaw.data(), 1, realRaw.size(), fp) == realRaw.size());
        std::fclose(fp);
        verifyDataset(realRaw, true);
        std::printf("OK: verified real particles.bin (%zu bytes) + synthetic + settings\n",
                    realRaw.size());
    } else {
        std::printf("OK: verified synthetic particles.bin + settings\n");
    }
    return 0;
}
"""


class SmokeParticlesContractTest(unittest.TestCase):
    def test_librealracing3_particle_reload_vas_pinned(self):
        data = MAIN_SO.read_bytes()
        # 0x1404ED4: adrp x8, 0x1f6f000 (0xF0005B48)
        # 0x1404ED8: ldr x8, [x8, #440] (0xF940DD08) -> GOT slot 0x1F6F1B8
        # 0x1404EE0: ldr x20, [x8]      (0xF9400114)
        # 0x1404F18: bl 0x11BA930       (0x97F6D686)
        self.assertEqual(struct.unpack_from("<I", data, 0x1404ED4)[0], 0xF0005B48)
        self.assertEqual(struct.unpack_from("<I", data, 0x1404ED8)[0], 0xF940DD08)
        self.assertEqual(struct.unpack_from("<I", data, 0x1404EE0)[0], 0xF9400114)
        self.assertEqual(struct.unpack_from("<I", data, 0x1404F18)[0], 0x97F6D686)
        # 0x11BA978: ldrb w8, [x1] (libc++ short/long check)
        self.assertEqual(struct.unpack_from("<I", data, 0x11BA978)[0], 0x39400028)
        # 0x11BA9DC: mov w9, #0x3e8 (1000-particle pool)
        self.assertEqual(struct.unpack_from("<I", data, 0x11BA9DC)[0], 0x52807D09)

    def test_host_cpp_particles_and_settings_runtime(self):
        build_dir = REPO / ".build"
        build_dir.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=build_dir, prefix="smoke-test-") as work:
            work_path = Path(work)
            driver = work_path / "test_driver.cpp"
            driver.write_text(HOST_TEST_CPP, encoding="utf-8")
            exe = work_path / ("smoke_test.exe" if os.name == "nt" else "smoke_test")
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
                    str(PARTICLES_CPP),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            args = [str(exe)]
            if CORE_ROMFS.is_file():
                real_bin = work_path / "particles.bin"
                real_bin.write_bytes(
                    extract_romfs_file(CORE_ROMFS, "files/.depot/particles/particles.bin")
                )
                self.assertEqual(real_bin.stat().st_size, 15739)
                args.append(str(real_bin))
            res = subprocess.run(args, check=True, capture_output=True, text=True, timeout=20)
            self.assertIn("OK:", res.stdout)

    def test_source_wiring_and_hardware_safety_invariants(self):
        # Zero std::mutex in non-comment code of particle, filesystem, and overlay modules
        for path in (PARTICLES_HPP, PARTICLES_CPP, FS_CPP, CURRENCY_CPP):
            code = "\n".join(
                line.split("//", 1)[0]
                for line in path.read_text(encoding="utf-8").splitlines()
            )
            self.assertNotIn("std::mutex", code, f"std::mutex forbidden in {path.name}")

        fs_src = FS_CPP.read_text(encoding="utf-8")
        self.assertIn('#include "rr3/guest_particles.hpp"', fs_src)
        self.assertIn("maybeSubstituteParticles(path, resolution);", fs_src)
        self.assertIn("[[gnu::noinline]] bool maybeSubstituteParticles(", fs_src)
        fn_start = fs_src.index("[[gnu::noinline]] bool maybeSubstituteParticles(const char* guestPath,\n")
        fn_body = fs_src[fn_start : fn_start + 4800]
        self.assertIn("sdStatCacheInvalidate(outPath);", fn_body)
        self.assertIn("resolution.fallback[0] = '\\0';", fn_body)
        self.assertIn('"particles-substitute"', fn_body)

        cur_src = CURRENCY_CPP.read_text(encoding="utf-8")
        self.assertIn("kParticleSysGotElfVa = 0x1F6F1B8ULL", cur_src)
        self.assertIn("kParticleLoadFromFileElfVa = 0x11BA930ULL", cur_src)
        self.assertIn("kSwitchRowCount = 15", cur_src)
        self.assertIn("reloadGuestParticlesLive(", cur_src)
        self.assertIn('"particles-live-reload"', cur_src)
        self.assertIn("SMOKE & PARTICLES", cur_src)
        self.assertIn("烟雾与粒子特效", cur_src)

        conf_src = CONF_EXAMPLE.read_text(encoding="utf-8")
        self.assertIn("smoke_effect=enhanced", conf_src)


if __name__ == "__main__":
    unittest.main()
