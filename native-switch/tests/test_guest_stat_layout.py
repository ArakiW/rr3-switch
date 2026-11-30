"""Exercise the production stat encoder and guest fstat import without libnx.

The guest calls stat(path, sp), loads mode via ldr w8,[sp,#0x10] at
0x12a4c3c, then (for a regular file) reads its length at +0x30. Use raw
loads, not the shim's field names: the latter passed with the wrong layout.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function_body(source, name):
    start = source.index("int " + name + "(")
    return source[start:source.index("\n}", start) + 2]


def check(source):
    resolver = (ROOT / "source/symbol_resolver.cpp").read_text(encoding="utf-8")
    assert 'RR3_SHIM("fstat", censusFstat)' in resolver
    census = function_body(resolver, "censusFstat")
    wrapper = function_body(source, "guestFstat") if "int guestFstat(" in source else ""
    mode = next(line for line in source.splitlines() if line.startswith("constexpr int kStatBionicMode ="))
    encoder = source[source.index("struct BionicStat {"):source.index("int statBionicModeForLog() {")]
    # Model host values by name so this test also runs on Windows, whose
    # CRT has a different struct stat and no POSIX timespec members.
    program = """
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <cerrno>
struct stat {
    uint64_t st_dev, st_ino, st_rdev;
    uint32_t st_mode, st_nlink, st_uid, st_gid;
    int64_t st_size, st_blksize, st_blocks;
    struct { int64_t tv_sec, tv_nsec; } st_atim, st_mtim, st_ctim;
};
static struct stat fdInfo;
static int calls, taps;
static int fstat(int fd, struct stat* output) {
    ++calls;
    if (fd != 31) { errno = EBADF; return -1; }
    if (!output) { errno = EFAULT; return -1; }
    std::memcpy(output, &fdInfo, sizeof(fdInfo)); return 0;
}
#define CENSUS_IMPORT(name) (++taps)
""" + mode + "\n" + encoder + wrapper + "\n" + census + r"""
template<class T> T load(const unsigned char* p) {
    T result; std::memcpy(&result, p, sizeof result); return result;
}
int main() {
    const struct { uint32_t type; int64_t size; } cases[] = {
        {0100000u, 3418}, {0100000u, 4880}, {0040000u, 0},
        {0010000u, 0}, {0140000u, 0}, {0020000u, 0}, // FIFO, socket, character device
    };
    for (const auto& item : cases) {
        struct stat host{};
        host.st_mode = item.type | 0644;
        host.st_ino = 0x7654321000000000ULL; // must not be mistaken for mode
        host.st_rdev = 7; host.st_nlink = 3; host.st_uid = 42; host.st_gid = 84;
        host.st_size = item.size;
        host.st_blksize = 512; host.st_blocks = 8; host.st_atim.tv_sec = 123;
        unsigned char storage[130]; std::memset(storage, 0xa5, sizeof storage);
        auto* p = storage + 1;  // unaligned caller buffer, with a canary at each end
        writeBionicStat(host, p);
        if (kStatBionicMode == 1 && load<uint32_t>(p+0x10) != host.st_mode) { std::puts("wrong guest mode at +0x10"); return 1; }
        if (kStatBionicMode == 1 && (load<uint64_t>(p+8) != host.st_ino || load<uint32_t>(p+20) != 3 ||
            load<uint32_t>(p+24) != 42 || load<uint32_t>(p+28) != 84 ||
            load<uint64_t>(p+32) != 7 || load<uint64_t>(p+40) != 0 ||
            load<int64_t>(p+48) != host.st_size || load<int32_t>(p+56) != 512 ||
            load<int32_t>(p+60) != 0 || load<int64_t>(p+64) != 8 ||
            load<int64_t>(p+72) != 123 || load<uint64_t>(p+120) != 0)) return 2;
        if (storage[0] != 0xa5 || storage[129] != 0xa5) return 2;
        if (kStatBionicMode == 0 && std::memcmp(p, &host, sizeof(host)) != 0) return 8;
        if (kStatBionicMode == 2 && load<int64_t>(p+48) != host.st_size) return 9;
        fdInfo = host;
        alignas(8) unsigned char result[144]; std::memset(result, 0xa5, sizeof result);
        auto* out = reinterpret_cast<struct stat*>(result + 8);
        calls = taps = 0;
        if (censusFstat(31, out) != 0 || calls != 1 || taps != 1 ||
            std::memcmp(result + 8, p, 128) != 0) {
            std::puts("guest fstat bytes differ from stat or fd call count changed"); return 3;
        }
        if (result[7] != 0xa5 || result[136] != 0xa5) return 4;
        std::memset(result, 0xa5, sizeof result); calls = 0; errno = 0;
        if (censusFstat(-17, out) != -1 || calls != 1 || errno != EBADF) return 5;
        for (unsigned char b : result) if (b != 0xa5) return 6;
        errno = 0;
        if (censusFstat(31, nullptr) != -1 || errno != EFAULT) return 7;
    }
}
"""
    build = ROOT.parent / ".build"
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        exe = Path(tmp) / ("stat-test.exe" if os.name == "nt" else "stat-test")
        for layout in (mode, "constexpr int kStatBionicMode = 0;", "constexpr int kStatBionicMode = 2;"):
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-x", "c++", "-", "-o", str(exe)],
                           input=program.replace(mode, layout, 1), text=True, check=True)
            subprocess.run([str(exe)], check=True)


def test_guest_stat_layout():
    check((ROOT / "source/guest_filesystem.cpp").read_text(encoding="utf-8"))


if __name__ == "__main__":
    test_guest_stat_layout()
    print("PASS: stat/fstat ABI, fd types, error paths, bounds and layout modes 1/0/2")
