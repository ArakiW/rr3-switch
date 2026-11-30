"""Run the shared read fallback against case-sensitive synthetic volume paths."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def test_vehicle_livery_case():
    source = (ROOT / 'source/guest_filesystem.cpp').read_text(encoding='utf-8')
    start = source.index('std::string vehicleLiveryCasePath(')
    resolver = source[start:source.index('bool rejectReadOnlyWrite(', start)]
    for entry in ('std::FILE* guestFopen(', 'int guestOpen(', 'int guestStat('):
        body_start = source.index(entry)
        body_end = source.index('\n}', body_start)
        assert 'withVehicleLiveryReadFallback(resolution, path,' in source[body_start:body_end]

    fixture = r'''
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>

struct Resolution { char primary[512]; char fallback[512]; };
namespace rr3 { bool gfxPerCallLog() { return false; } }
constexpr char kProbeSubtree[] = "unused";
const char* gResolveApi = nullptr;
const char* gConsistentListServed = nullptr;
const char* gConsistentBaseListServed = nullptr;
struct {
    const char* served;
    char source[256];
    char destination[256];
    unsigned entries, rewritten, kept;
} gConsistentGuiList{};
std::vector<std::string> liveryLines;
void appendGuestBootLine(const char*, const char* phase, unsigned, unsigned, const char* detail) {
    if (std::strcmp(phase, "vehicle-livery-file") == 0) liveryLines.emplace_back(detail);
}
void logAssetListRequest(const char*, const Resolution&, bool, int, int) {}
bool isAssetListPath(const char*) { return false; }
bool isGuiAssetsManifestPath(const char*) { return false; }
bool isConsistentListPath(const char*) { return false; }
bool isConsistentBaseListPath(const char*) { return false; }
bool isConsistentGuiBaseListPath(const char*) { return false; }
const char* completedManifestPath() { return nullptr; }
const char* rewrittenListPath(const char*) { return nullptr; }
bool digestFileShallow(const char*, char*, size_t, unsigned long long*) { return false; }
bool rewriteVehicleBodyAlias(const char*, char*, size_t) { return false; }
bool resolvePath(const char*, bool, Resolution&) { return false; }
bool startsWith(const char* value, const char* prefix) {
    return value && std::strncmp(value, prefix, std::strlen(prefix)) == 0;
}
bool appLocalPath(const char*, char* out, size_t size) {
    return std::snprintf(out, size, "sdmc:/model/livery/panel.dds.z") > 0;
}
'''

    checks = r'''
int main() {
    const Resolution resolution{
        "rr3veh2:/files/.depot/vehicles/model/livery/panel.dds.z",
        "rr3core:/files/apk/res/vehicles/model/livery/panel.dds.z",
    };
    const std::string alternate = "rr3veh2:/files/.depot/vehicles/model/Livery/panel.dds.z";
    const std::string card = "sdmc:/model/livery/panel.dds.z";
    std::vector<std::string> attempts;
    std::string served;
    const auto run = [&](const std::string& exact, int primaryError, int alternateError = 0) {
        attempts.clear();
        served.clear();
        return withReadFallback(resolution, "vehicles/model/livery/panel.dds.z",
                                [&](const char* candidate) {
            attempts.emplace_back(candidate);
            if (exact == candidate || (alternate == candidate && alternateError == 0)) {
                served = candidate;
                errno = 0;
                return 0;
            }
            errno = ENOENT;
            if (attempts.size() == 1) errno = primaryError;
            if (alternate == candidate) errno = alternateError;
            return -1;
        });
    };
    assert(run({}, ENOENT) == 0 && served == alternate && attempts.size() == 4);
    assert(run(resolution.primary, ENOENT) == 0 && served == resolution.primary && attempts.size() == 1);
    assert(run(resolution.fallback, ENOENT) == 0 && served == resolution.fallback && attempts.size() == 2);
    assert(run(card, ENOENT) == 0 && served == card && attempts.size() == 3);
    assert(run({}, EACCES) == -1 && served.empty());
    assert(run({}, ENOENT, ENOENT) == -1 && served.empty() && errno == ENOENT);
    assert(run({}, ENOENT, EACCES) == -1 && served.empty() && errno == EACCES);
    assert(vehicleLiveryCasePath(nullptr).empty());
    assert(vehicleLiveryCasePath(alternate.c_str()).empty());
    assert(vehicleLiveryCasePath("rr3veh2:/files/.depot/vehicles/model/livery/").empty());
    assert(vehicleLiveryCasePath("rr3veh2:/files/.depot/vehicles/model/extra/livery/panel.dds.z").empty());
    assert(vehicleLiveryCasePath("rr3core:/files/.depot/vehicles/model/livery/panel.dds.z").empty());
    assert(vehicleLiveryCasePath("sdmc:/files/.depot/vehicles/model/livery/panel.dds.z").empty());
    const auto openAlternate = [&](const char* candidate) {
        if (candidate == alternate) return 0;
        errno = ENOENT;
        return -1;
    };
    const char* guestPath = "vehicles/model/livery/panel.dds.z";
    assert(withVehicleLiveryReadFallback(resolution, guestPath, "open", openAlternate) == 0);
    assert(liveryLines.size() == 1 && liveryLines.back().find(alternate) != std::string::npos);
    assert(withVehicleLiveryReadFallback(resolution, guestPath, "open", openAlternate) == 0);
    assert(liveryLines.size() == 1);
    const auto denied = [](const char*) { errno = EACCES; return -1; };
    assert(withVehicleLiveryReadFallback(resolution, guestPath, "open", denied) == -1);
    assert(errno == EACCES && liveryLines.size() == 2);
    assert(liveryLines.back().find("rc=-1") != std::string::npos);
}
'''
    compiler = os.getenv('RR3_HOST_CXX') or shutil.which('g++') or shutil.which('clang++')
    if not compiler:
        raise RuntimeError('Set RR3_HOST_CXX to a host C++ compiler')
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / ('livery.exe' if os.name == 'nt' else 'livery')
        subprocess.run([compiler, '-x', 'c++', '-std=c++17', '-', '-o', str(exe)],
                       input=fixture + resolver + checks, text=True, check=True)
        subprocess.run([str(exe)], check=True, timeout=10)


if __name__ == '__main__':
    test_vehicle_livery_case()
    print('PASS: exact asset paths take priority over the livery directory case fallback')
