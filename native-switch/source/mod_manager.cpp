#include "rr3/mod_manager.hpp"

#include "rr3/aoc_mounts.hpp"
#include "rr3/guest_filesystem.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/switch_platform.hpp"

#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

namespace rr3 {
namespace {

constexpr const char* kCarModsDir = "sdmc:/switch/rr3-native-rehost/mods/cars";
constexpr const char* kTrackModsDir = "sdmc:/switch/rr3-native-rehost/mods/tracks";
constexpr const char* kSdHotfixCarModsDir = "sdmc:/switch/rr3-native-rehost/hotfix_mods/cars";
constexpr const char* kSdHotfixTrackModsDir = "sdmc:/switch/rr3-native-rehost/hotfix_mods/tracks";
constexpr const char* kRomfsHotfixCarModsDir = "romfs:/hotfix_mods/cars";
constexpr const char* kRomfsHotfixTrackModsDir = "romfs:/hotfix_mods/tracks";
constexpr const char* kRomfsCarModsDir = "romfs:/mods/cars";
constexpr const char* kRomfsTrackModsDir = "romfs:/mods/tracks";
constexpr const char* kModLogPath = "sdmc:/switch/rr3-native-rehost.guest-view.log";
constexpr const char* kModIndexCachePath = "sdmc:/switch/rr3-native-rehost/cache/mod_index_v3.bin";
constexpr const char* kModIndexCacheTmpPath = "sdmc:/switch/rr3-native-rehost/cache/mod_index_v3.bin.tmp";
constexpr uint32_t kModIndexCacheMagic = 0x52334D43u;  // "R3MC"
constexpr uint32_t kModIndexCacheVersion = 3u;

std::atomic<bool> g_hasSdHotfixCarDir{false};
std::atomic<bool> g_hasSdHotfixTrackDir{false};
std::atomic<bool> g_hasRomfsHotfixCarDir{false};
std::atomic<bool> g_hasRomfsHotfixTrackDir{false};
char g_aocHotfixCarDirs[kMaxAocMounts][48]{};
char g_aocHotfixTrackDirs[kMaxAocMounts][48]{};
std::atomic<int> g_aocHotfixCarDirCount{0};
std::atomic<int> g_aocHotfixTrackDirCount{0};

Mutex g_modMutex = 0;
InstalledModInfo g_carMods[kMaxInstalledMods]{};
int g_carModCount = 0;
int g_activeCarIdx = -1;

InstalledModInfo g_trackMods[kMaxInstalledMods]{};
int g_trackModCount = 0;
int g_activeTrackIdx = -1;

struct ModIndexCacheHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t structSize;
    uint32_t carCount;
    uint32_t trackCount;
    uint32_t reserved;
    uint64_t key;
};

void mixModKeyU64(uint64_t& h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
}

void mixModKeyStr(uint64_t& h, const char* s) {
    if (s == nullptr) return;
    for (const char* p = s; *p != '\0'; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 1099511628211ULL;
    }
    h ^= 0xFFu;
    h *= 1099511628211ULL;
}

void mixModKeyFileStat(uint64_t& h, const char* path) {
    struct stat st{};
    if (path != nullptr && ::stat(path, &st) == 0) {
        mixModKeyU64(h, 1ULL);
        mixModKeyU64(h, static_cast<uint64_t>(st.st_size));
        const bool isRomfs = (std::strncmp(path, "romfs:", 6) == 0 ||
                              std::strncmp(path, "aoc", 3) == 0 ||
                              std::strncmp(path, "rr3", 3) == 0);
        if (isRomfs) {
            // libnx romfs_stat() sets st_mtime = boot time(NULL); hash st_ino + build stamp instead!
            mixModKeyU64(h, static_cast<uint64_t>(st.st_ino));
            mixModKeyStr(h, __DATE__ " " __TIME__);
        } else {
            mixModKeyU64(h, static_cast<uint64_t>(st.st_mtime));
        }
    } else {
        mixModKeyU64(h, 0ULL);
    }
}

void mixModKeySdDir(uint64_t& h, const char* dirPath) {
    mixModKeyStr(h, dirPath);
    DIR* d = ::opendir(dirPath);
    if (d == nullptr) {
        mixModKeyU64(h, 0ULL);
        return;
    }
    uint64_t xorAcc = 0;
    uint64_t sumAcc = 0;
    uint64_t count = 0;
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        uint64_t eh = 1469598103934665603ULL;
        mixModKeyStr(eh, ent->d_name);
        char jsonPath[320]{};
        std::snprintf(jsonPath, sizeof(jsonPath), "%s/%s/mod.json", dirPath, ent->d_name);
        mixModKeyFileStat(eh, jsonPath);
        xorAcc ^= eh;
        sumAcc += eh;
        ++count;
    }
    ::closedir(d);
    mixModKeyU64(h, count + 1ULL);
    mixModKeyU64(h, xorAcc);
    mixModKeyU64(h, sumAcc);
}

uint64_t computeModIndexCacheKey(int aocHfCars, int aocHfTracks) {
    uint64_t h = 1469598103934665603ULL;
    mixModKeyU64(h, kModIndexCacheVersion);
    mixModKeyU64(h, static_cast<uint64_t>(sizeof(InstalledModInfo)));
    mixModKeyU64(h, static_cast<uint64_t>(aocMountedCount()));
    mixModKeyU64(h, aocMountsFingerprint());
    mixModKeyU64(h, static_cast<uint64_t>(aocHfCars));
    mixModKeyU64(h, static_cast<uint64_t>(aocHfTracks));
    mixModKeyU64(h, g_hasRomfsHotfixCarDir.load(std::memory_order_relaxed) ? 1ULL : 0ULL);
    mixModKeyU64(h, g_hasRomfsHotfixTrackDir.load(std::memory_order_relaxed) ? 1ULL : 0ULL);
    mixModKeyFileStat(h, "romfs:/libRealRacing3.so");
    mixModKeySdDir(h, kCarModsDir);
    mixModKeySdDir(h, kTrackModsDir);
    mixModKeySdDir(h, kSdHotfixCarModsDir);
    mixModKeySdDir(h, kSdHotfixTrackModsDir);
    return h == 0 ? 1ULL : h;
}

bool tryLoadModIndexCacheLocked(uint64_t expectedKey) {
    std::FILE* fp = std::fopen(kModIndexCachePath, "rb");
    if (fp == nullptr) return false;
    ModIndexCacheHeader hdr{};
    const bool hdrOk = (std::fread(&hdr, sizeof(hdr), 1, fp) == 1) &&
                       hdr.magic == kModIndexCacheMagic &&
                       hdr.version == kModIndexCacheVersion &&
                       hdr.structSize == sizeof(InstalledModInfo) &&
                       hdr.key == expectedKey &&
                       hdr.carCount <= kMaxInstalledMods &&
                       hdr.trackCount <= kMaxInstalledMods;
    if (!hdrOk) {
        std::fclose(fp);
        return false;
    }
    const bool carsOk = (hdr.carCount == 0) ||
                        (std::fread(g_carMods, sizeof(InstalledModInfo), hdr.carCount, fp) == hdr.carCount);
    const bool tracksOk = carsOk && ((hdr.trackCount == 0) ||
                        (std::fread(g_trackMods, sizeof(InstalledModInfo), hdr.trackCount, fp) == hdr.trackCount));
    std::fclose(fp);
    if (!tracksOk) {
        g_carModCount = 0;
        g_trackModCount = 0;
        return false;
    }
    g_carModCount = static_cast<int>(hdr.carCount);
    g_trackModCount = static_cast<int>(hdr.trackCount);
    return true;
}

void saveModIndexCacheLocked(uint64_t key) {
    ::mkdir("sdmc:/switch/rr3-native-rehost/cache", 0777);
    std::FILE* fp = std::fopen(kModIndexCacheTmpPath, "wb");
    if (fp == nullptr) return;
    ModIndexCacheHeader hdr{};
    hdr.magic = kModIndexCacheMagic;
    hdr.version = kModIndexCacheVersion;
    hdr.structSize = static_cast<uint32_t>(sizeof(InstalledModInfo));
    hdr.carCount = static_cast<uint32_t>(g_carModCount);
    hdr.trackCount = static_cast<uint32_t>(g_trackModCount);
    hdr.key = key;
    bool ok = (std::fwrite(&hdr, sizeof(hdr), 1, fp) == 1);
    if (ok && g_carModCount > 0) {
        ok = (std::fwrite(g_carMods, sizeof(InstalledModInfo), static_cast<size_t>(g_carModCount), fp) ==
              static_cast<size_t>(g_carModCount));
    }
    if (ok && g_trackModCount > 0) {
        ok = (std::fwrite(g_trackMods, sizeof(InstalledModInfo), static_cast<size_t>(g_trackModCount), fp) ==
              static_cast<size_t>(g_trackModCount));
    }
    const int closed = std::fclose(fp);
    if (ok && closed == 0) {
        ::remove(kModIndexCachePath);
        ::rename(kModIndexCacheTmpPath, kModIndexCachePath);
    } else {
        ::remove(kModIndexCacheTmpPath);
    }
}

// Lock-free fast-path gate so VFS checks cost 1 atomic load when no mods are active.
std::atomic<bool> g_anyModActive{false};
std::atomic<bool> g_carModActive{false};
std::atomic<bool> g_trackModActive{false};

// Track mod VFS overlay scoping gate: defaults to FALSE at boot so RR3's
// native Brands Hatch Garage/Showroom stage and normal Career pre-race intro
// cameras are NEVER hijacked by an AC track mod. Armed ONLY during an explicit
// Custom Race / Time Trial on an AC track mod and auto-disarmed the instant
// CGlobal->sceneState (G + 448) transitions back out of InRace (1).
constexpr uintptr_t kModGuestSceneStateOff = 448ULL;
std::atomic<bool> g_trackOverlayArmed{false};
std::atomic<bool> g_trackOverlayLaunching{false};
std::atomic<uintptr_t> g_guestGlobalAddr{0};

bool startsWithNoCase(const char* str, const char* prefix) {
    if (str == nullptr || prefix == nullptr) return false;
    while (*prefix != '\0') {
        if (*str == '\0') return false;
        if (std::tolower(static_cast<unsigned char>(*str)) !=
            std::tolower(static_cast<unsigned char>(*prefix))) {
            return false;
        }
        ++str;
        ++prefix;
    }
    return true;
}

bool fileExistsHost(const char* path) {
    struct stat st{};
    return path != nullptr && path[0] != '\0' && ::stat(path, &st) == 0 &&
           S_ISREG(st.st_mode);
}

// Lightweight flat JSON string/number extractor for mod.json (no exceptions, no heap).
bool extractJsonString(const char* json, const char* key, char* out, size_t outSize) {
    if (json == nullptr || key == nullptr || out == nullptr || outSize == 0) {
        return false;
    }
    out[0] = '\0';
    char pattern[80];
    std::snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = std::strstr(json, pattern);
    if (p == nullptr) return false;
    p += std::strlen(pattern);
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p != ':') return false;
    ++p;
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p != '"') return false;
    ++p;
    size_t dst = 0;
    while (*p != '\0' && *p != '"' && dst + 1 < outSize) {
        if (*p == '\\' && p[1] != '\0') {
            ++p;
        }
        out[dst++] = *p++;
    }
    out[dst] = '\0';
    return dst > 0;
}

bool extractJsonInt(const char* json, const char* key, int* outVal) {
    if (json == nullptr || key == nullptr || outVal == nullptr) return false;
    char pattern[80];
    std::snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = std::strstr(json, pattern);
    if (p == nullptr) return false;
    p += std::strlen(pattern);
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p != ':') return false;
    ++p;
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p == '\0' || (!std::isdigit(static_cast<unsigned char>(*p)) && *p != '-')) {
        return false;
    }
    *outVal = static_cast<int>(std::strtol(p, nullptr, 10));
    return true;
}

bool extractJsonFloat(const char* json, const char* key, float* outVal) {
    if (json == nullptr || key == nullptr || outVal == nullptr) return false;
    char pattern[80];
    std::snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = std::strstr(json, pattern);
    if (p == nullptr) return false;
    p += std::strlen(pattern);
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p != ':') return false;
    ++p;
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p == '\0' || (!std::isdigit(static_cast<unsigned char>(*p)) && *p != '-' && *p != '.')) {
        return false;
    }
    char* endPtr = nullptr;
    const float val = std::strtof(p, &endPtr);
    if (endPtr == p) return false;
    *outVal = val;
    return true;
}

bool extractJsonBoolOrInt(const char* json, const char* key, bool* outVal) {
    if (json == nullptr || key == nullptr || outVal == nullptr) return false;
    char pattern[80];
    std::snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = std::strstr(json, pattern);
    if (p == nullptr) return false;
    p += std::strlen(pattern);
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p != ':') return false;
    ++p;
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (std::strncmp(p, "true", 4) == 0) { *outVal = true; return true; }
    if (std::strncmp(p, "false", 5) == 0) { *outVal = false; return true; }
    if (std::isdigit(static_cast<unsigned char>(*p)) || *p == '-') {
        *outVal = (std::strtol(p, nullptr, 10) != 0);
        return true;
    }
    return false;
}

int extractJsonFloatArray(const char* json, const char* key, float* outArr, int maxN) {
    if (json == nullptr || key == nullptr || outArr == nullptr || maxN <= 0) return 0;
    char pattern[80];
    std::snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = std::strstr(json, pattern);
    if (p == nullptr) return 0;
    p += std::strlen(pattern);
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p != ':') return 0;
    ++p;
    while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (*p != '[') return 0;
    ++p;
    int count = 0;
    while (*p != '\0' && *p != ']' && count < maxN) {
        while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == ',' || *p == '\r' || *p == '\n')) ++p;
        if (*p == ']' || *p == '\0') break;
        char* endPtr = nullptr;
        const float v = std::strtof(p, &endPtr);
        if (endPtr == p) break;
        outArr[count++] = v;
        p = endPtr;
    }
    return count;
}

bool containsWordNoCase(const char* haystack, const char* word) {
    if (haystack == nullptr || word == nullptr || word[0] == '\0') return false;
    const size_t wlen = std::strlen(word);
    auto isSep = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return c == '\0' || (!std::isalpha(u));
    };
    for (const char* p = haystack; *p != '\0'; ++p) {
        if (p != haystack && !isSep(p[-1])) continue;
        size_t i = 0;
        while (i < wlen && p[i] != '\0' &&
               std::tolower(static_cast<unsigned char>(p[i])) ==
                   std::tolower(static_cast<unsigned char>(word[i]))) {
            ++i;
        }
        if (i == wlen && isSep(p[wlen])) {
            return true;
        }
    }
    return false;
}

void scanModDirectoryLocked(const char* baseDir, bool isTrack,
                            InstalledModInfo* outArr, int* outCount,
                            bool appendUnique) {
    if (!appendUnique) {
        *outCount = 0;
    }
    DIR* dir = ::opendir(baseDir);
    if (dir == nullptr) {
        return;
    }
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr &&
           *outCount < static_cast<int>(kMaxInstalledMods)) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        char modDir[256];
        const int n = std::snprintf(modDir, sizeof(modDir), "%s/%s", baseDir, ent->d_name);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(modDir)) {
            continue;
        }
        if (ent->d_type != DT_DIR) {
            if (ent->d_type != DT_UNKNOWN) {
                continue;
            }
            struct stat st{};
            if (::stat(modDir, &st) != 0 || !S_ISDIR(st.st_mode)) {
                continue;
            }
        }
        char jsonPath[288];
        std::snprintf(jsonPath, sizeof(jsonPath), "%s/mod.json", modDir);
        std::FILE* fp = std::fopen(jsonPath, "rb");
        if (fp == nullptr) {
            continue;
        }
        char jsonBuf[6144]{};
        const size_t r = std::fread(jsonBuf, 1, sizeof(jsonBuf) - 1, fp);
        std::fclose(fp);
        jsonBuf[r] = '\0';

        InstalledModInfo info{};
        info.isTrack = isTrack;
        std::snprintf(info.rootPath, sizeof(info.rootPath), "%s", modDir);
        if (!extractJsonString(jsonBuf, "id", info.id, sizeof(info.id))) {
            std::snprintf(info.id, sizeof(info.id), "%s", ent->d_name);
        }
        if (!extractJsonString(jsonBuf, "name", info.name, sizeof(info.name))) {
            std::snprintf(info.name, sizeof(info.name), "%s", info.id);
        }
        extractJsonString(jsonBuf, "brand", info.brand, sizeof(info.brand));
        extractJsonString(jsonBuf, "donor", info.donor, sizeof(info.donor));
        extractJsonString(jsonBuf, "donor_folder", info.donorFolder, sizeof(info.donorFolder));
        int tid = -1;
        if (extractJsonInt(jsonBuf, "donor_track_id", &tid)) {
            info.donorTrackId = tid;
        } else if (isTrack) {
            info.donorTrackId = 22;  // Default Brands Hatch Indy slot
        }
        int lenM = 0;
        if (extractJsonInt(jsonBuf, "length_m", &lenM)) {
            info.lengthMeters = lenM;
        }
        bool rallyFlag = false;
        if (extractJsonBoolOrInt(jsonBuf, "is_rally", &rallyFlag)) {
            info.isRally = rallyFlag;
        }
        if (isTrack) {
            if (!extractJsonString(jsonBuf, "surface", info.surface, sizeof(info.surface))) {
                std::snprintf(info.surface, sizeof(info.surface), "%s", "tarmac");
            }
            int gPct = 0;
            if (extractJsonInt(jsonBuf, "gravel_pct", &gPct)) {
                info.gravelPct = (gPct < 0) ? 0 : ((gPct > 100) ? 100 : gPct);
            }
        }
        if (!isTrack) {
            extractJsonString(jsonBuf, "rally_class", info.rallyClass, sizeof(info.rallyClass));
            float ps = 1.0f;
            float bs = 1.0f;
            float topKmh = 0.0f;
            const bool hasPs = extractJsonFloat(jsonBuf, "power_scale", &ps);
            const bool hasBs = extractJsonFloat(jsonBuf, "brake_scale", &bs);
            const bool hasTop = extractJsonFloat(jsonBuf, "top_speed_kmh", &topKmh);
            extractJsonFloat(jsonBuf, "mass_kg", &info.massKg);
            extractJsonFloat(jsonBuf, "bhp", &info.bhp);
            extractJsonFloat(jsonBuf, "torque_nm", &info.torqueNm);
            extractJsonFloat(jsonBuf, "brake_torque_nm", &info.brakeTorqueNm);
            extractJsonString(jsonBuf, "drivetrain", info.drivetrain, sizeof(info.drivetrain));
            float dims[3]{};
            if (extractJsonFloatArray(jsonBuf, "dimensions_m", dims, 3) == 3 &&
                dims[0] > 0.5f && dims[1] > 0.5f && dims[2] > 1.5f) {
                info.chassisWidthM = dims[0];
                info.chassisHeightM = dims[1];
                info.chassisLengthM = dims[2];
            }
            int gearsVal = 0;
            if (extractJsonInt(jsonBuf, "gears", &gearsVal) && gearsVal >= 1 && gearsVal <= 9) {
                info.gears = gearsVal;
            }
            bool evVal = false;
            if (extractJsonBoolOrInt(jsonBuf, "is_ev", &evVal)) {
                info.isEv = evVal;
            }
            int rpmVal = 0;
            if (extractJsonInt(jsonBuf, "max_rpm", &rpmVal) && rpmVal >= 3000 && rpmVal <= 40000) {
                info.maxRpm = rpmVal;
            }
            info.gearFracCount = extractJsonFloatArray(jsonBuf, "gear_fracs", info.gearFracs, 9);

            // Legacy mod.json fallback (e.g. pre-v0.41.4 or private-key Chinese EV mods):
            // check dash_hud.json and word-boundary EV model names (never false-matching Evora/Evo!).
            if (info.gears == 0) {
                char dashPath[288];
                std::snprintf(dashPath, sizeof(dashPath), "%s/dash_hud.json", modDir);
                std::FILE* dfp = std::fopen(dashPath, "rb");
                if (dfp != nullptr) {
                    char dbuf[2048]{};
                    const size_t dr = std::fread(dbuf, 1, sizeof(dbuf) - 1, dfp);
                    std::fclose(dfp);
                    dbuf[dr] = '\0';
                    int dg = 0;
                    if (extractJsonInt(dbuf, "gears", &dg) && dg >= 1 && dg <= 9) {
                        info.gears = dg;
                    }
                    bool dev = false;
                    if (extractJsonBoolOrInt(dbuf, "is_ev", &dev)) {
                        info.isEv = dev;
                    }
                    if (info.gearFracCount == 0) {
                        info.gearFracCount = extractJsonFloatArray(dbuf, "gear_fracs", info.gearFracs, 9);
                    }
                }
            }
            if (info.gears == 0) {
                char tag[192];
                std::snprintf(tag, sizeof(tag), "%s %s", info.id, info.name);
                static const char* const kTwoSpdEv[] = {"taycan", "etron", "mission"};
                static const char* const kOneSpdEv[] = {
                    "su7", "yu7", "xiaomi", "tesla", "plaid", "nio", "et5", "et7",
                    "zeekr", "yangwang", "rimac", "nevera", "evija", "cyberster",
                    "ff91", "airev", "voyah", "chaselight", "lixiang", "byd",
                    "xpeng", "aion", "avatr", "luxeed", "stelato", "lucid",
                    "rivian", "polestar", "battista", "ioniq", "ev6", "electric",
                    "ev"
                };
                // Check 2-speed EV models BEFORE "turbo" iceOverride so
                // "Porsche Taycan Turbo / Turbo S / Turbo GT" is never misclassified as ICE!
                for (const char* kw : kTwoSpdEv) {
                    if (containsWordNoCase(tag, kw)) {
                        info.gears = 2;
                        info.isEv = true;
                        info.gearFracs[0] = 0.48f;
                        info.gearFracs[1] = 1.0f;
                        info.gearFracCount = 2;
                        break;
                    }
                }
                const bool iceOverride =
                    containsWordNoCase(tag, "turbo") || containsWordNoCase(tag, "drift") ||
                    containsWordNoCase(tag, "r18") || containsWordNoCase(tag, "kart");
                if (info.gears == 0 && !iceOverride) {
                    for (const char* kw : kOneSpdEv) {
                        if (containsWordNoCase(tag, kw)) {
                            info.gears = 1;
                            info.isEv = true;
                            info.gearFracs[0] = 1.0f;
                            info.gearFracCount = 1;
                            break;
                        }
                    }
                }
            }
            if (hasPs || hasBs || hasTop || info.gears > 0) {
                if (ps < 0.35f) ps = 0.35f;
                if (ps > 3.00f) ps = 3.00f;
                if (bs < 0.45f) bs = 0.45f;
                if (bs > 2.50f) bs = 2.50f;
                if (topKmh > 0.0f) {
                    if (topKmh < 70.0f) topKmh = 70.0f;
                    if (topKmh > 480.0f) topKmh = 480.0f;
                }
                info.hasPhysics = true;
                info.powerScale = ps;
                info.brakeScale = bs;
                info.topSpeedKmh = topKmh;
            }
        }
        if (appendUnique) {
            bool dupId = false;
            for (int k = 0; k < *outCount; ++k) {
                if (std::strcmp(outArr[k].id, info.id) == 0) {
                    dupId = true;
                    break;
                }
            }
            if (dupId) continue;
        }
        outArr[*outCount] = info;
        ++(*outCount);
    }
    ::closedir(dir);

    // Fast O(N log N) alphabetical sort by id for stable UI ordering
    std::sort(outArr, outArr + *outCount,
              [](const InstalledModInfo& a, const InstalledModInfo& b) {
                  return std::strcmp(a.id, b.id) < 0;
              });
}

void updateAtomicFlagsLocked() {
    const bool carOn = (g_activeCarIdx >= 0 && g_activeCarIdx < g_carModCount);
    const bool trkOn = (g_activeTrackIdx >= 0 && g_activeTrackIdx < g_trackModCount);
    const bool trkArmed = g_trackOverlayArmed.load(std::memory_order_acquire);
    g_carModActive.store(carOn, std::memory_order_release);
    g_trackModActive.store(trkOn, std::memory_order_release);
    g_anyModActive.store(carOn || (trkOn && trkArmed), std::memory_order_release);
}

int findModByIdLocked(const InstalledModInfo* arr, int count, const char* id) {
    if (id == nullptr || id[0] == '\0') return -1;
    for (int i = 0; i < count; ++i) {
        if (std::strcmp(arr[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

}  // namespace

void modManagerInit() {
    modManagerRescan();
}

void modManagerRescan() {
    const uint64_t scanStartTick = armGetSystemTick();
    aocMountsInit();
    auto dirExists = [](const char* p) -> bool {
        struct stat st{};
        return ::stat(p, &st) == 0 && S_ISDIR(st.st_mode);
    };
    g_hasSdHotfixCarDir.store(dirExists(kSdHotfixCarModsDir), std::memory_order_release);
    g_hasSdHotfixTrackDir.store(dirExists(kSdHotfixTrackModsDir), std::memory_order_release);
    g_hasRomfsHotfixCarDir.store(dirExists(kRomfsHotfixCarModsDir), std::memory_order_release);
    g_hasRomfsHotfixTrackDir.store(dirExists(kRomfsHotfixTrackModsDir), std::memory_order_release);
    g_aocHotfixCarDirCount.store(0, std::memory_order_release);
    g_aocHotfixTrackDirCount.store(0, std::memory_order_release);
    const platform::SwitchSettings& s = switchPlatformSettings();
    mutexLock(&g_modMutex);
    const int aocCount = aocMountedCount();
    int aocHfCars = 0;
    int aocHfTracks = 0;
    // Descending order so higher-numbered future hotfix DLCs override DLC10.
    for (int i = aocCount - 1; i >= 0; --i) {
        const char* prefix = aocMountPrefixAt(i);
        if (prefix == nullptr) continue;
        char hfBuf[48]{};
        std::snprintf(hfBuf, sizeof(hfBuf), "%s/hotfix_mods/cars", prefix);
        if (dirExists(hfBuf) && aocHfCars < kMaxAocMounts) {
            std::snprintf(g_aocHotfixCarDirs[aocHfCars++], sizeof(g_aocHotfixCarDirs[0]), "%s", hfBuf);
        }
        std::snprintf(hfBuf, sizeof(hfBuf), "%s/hotfix_mods/tracks", prefix);
        if (dirExists(hfBuf) && aocHfTracks < kMaxAocMounts) {
            std::snprintf(g_aocHotfixTrackDirs[aocHfTracks++], sizeof(g_aocHotfixTrackDirs[0]), "%s", hfBuf);
        }
    }
    g_aocHotfixCarDirCount.store(aocHfCars, std::memory_order_release);
    g_aocHotfixTrackDirCount.store(aocHfTracks, std::memory_order_release);

    const uint64_t cacheKey = computeModIndexCacheKey(aocHfCars, aocHfTracks);
    const bool cacheHit = tryLoadModIndexCacheLocked(cacheKey);
    if (!cacheHit) {
        // Priority 1: SD card user overrides/additions
        scanModDirectoryLocked(kCarModsDir, false, g_carMods, &g_carModCount, false);
        scanModDirectoryLocked(kTrackModsDir, true, g_trackMods, &g_trackModCount, false);
        // Priority 1.5a: Installed AOC Hotfix DLC full-replacement mods (e.g. aoc10:/hotfix_mods/)
        for (int i = 0; i < aocHfCars; ++i) {
            scanModDirectoryLocked(g_aocHotfixCarDirs[i], false, g_carMods, &g_carModCount, true);
        }
        for (int i = 0; i < aocHfTracks; ++i) {
            scanModDirectoryLocked(g_aocHotfixTrackDirs[i], true, g_trackMods, &g_trackModCount, true);
        }
        // Priority 1.5b: Base NSP built-in hotfix mod overrides (take precedence over older AOC DLC packs!)
        scanModDirectoryLocked(kRomfsHotfixCarModsDir, false, g_carMods, &g_carModCount, true);
        scanModDirectoryLocked(kRomfsHotfixTrackModsDir, true, g_trackMods, &g_trackModCount, true);
        // Priority 2: Installed modular Switch DLC plugin NSPs (aoc01:/ .. aoc16:/)
        for (int i = 0; i < aocCount; ++i) {
            const char* prefix = aocMountPrefixAt(i);
            if (prefix == nullptr) continue;
            char dirBuf[128]{};
            std::snprintf(dirBuf, sizeof(dirBuf), "%s/mods/cars", prefix);
            scanModDirectoryLocked(dirBuf, false, g_carMods, &g_carModCount, true);
            std::snprintf(dirBuf, sizeof(dirBuf), "%s/mods/tracks", prefix);
            scanModDirectoryLocked(dirBuf, true, g_trackMods, &g_trackModCount, true);
        }
        // Priority 3: Built-in All-in-One NSP romfs:/mods/ (backwards compatibility)
        scanModDirectoryLocked(kRomfsCarModsDir, false, g_carMods, &g_carModCount, true);
        scanModDirectoryLocked(kRomfsTrackModsDir, true, g_trackMods, &g_trackModCount, true);
        saveModIndexCacheLocked(cacheKey);
    }
    g_activeCarIdx = findModByIdLocked(g_carMods, g_carModCount, s.activeCarMod);
    g_activeTrackIdx = findModByIdLocked(g_trackMods, g_trackModCount, s.activeTrackMod);
    updateAtomicFlagsLocked();

    const uint64_t tickFreq = armGetSystemTickFreq();
    const uint64_t scanMs = tickFreq != 0
        ? ((armGetSystemTick() - scanStartTick) * 1000ULL) / tickFreq
        : 0ULL;
    char details[288];
    std::snprintf(details, sizeof(details),
                  "cars=%d active_car=%s tracks=%d active_track=%s aoc_hf_cars=%d aoc_hf_tracks=%d cached=%d ms=%llu",
                  g_carModCount,
                  (g_activeCarIdx >= 0 ? g_carMods[g_activeCarIdx].id : "none"),
                  g_trackModCount,
                  (g_activeTrackIdx >= 0 ? g_trackMods[g_activeTrackIdx].id : "none"),
                  aocHfCars,
                  aocHfTracks,
                  cacheHit ? 1 : 0,
                  static_cast<unsigned long long>(scanMs));
    mutexUnlock(&g_modMutex);

    guestFilesystemClearSdStatCache();
    appendGuestBootLine(kModLogPath, "mod-scan", 0, 0, details);
}

int modManagerCarCount() {
    mutexLock(&g_modMutex);
    const int n = g_carModCount;
    mutexUnlock(&g_modMutex);
    return n;
}

const InstalledModInfo* modManagerCarAt(int index) {
    if (index < 0 || index >= g_carModCount) return nullptr;
    return &g_carMods[index];
}

int modManagerActiveCarIndex() {
    mutexLock(&g_modMutex);
    const int idx = g_activeCarIdx;
    mutexUnlock(&g_modMutex);
    return idx;
}

const InstalledModInfo* modManagerActiveCar() {
    mutexLock(&g_modMutex);
    const InstalledModInfo* out =
        (g_activeCarIdx >= 0 && g_activeCarIdx < g_carModCount)
            ? &g_carMods[g_activeCarIdx]
            : nullptr;
    mutexUnlock(&g_modMutex);
    return out;
}

bool modManagerSetActiveCarIndex(int index, bool persistToConfig) {
    char chosenId[64]{};
    mutexLock(&g_modMutex);
    if (index < -1 || index >= g_carModCount) {
        mutexUnlock(&g_modMutex);
        return false;
    }
    g_activeCarIdx = index;
    if (index >= 0) {
        std::snprintf(chosenId, sizeof(chosenId), "%s", g_carMods[index].id);
    }
    updateAtomicFlagsLocked();
    mutexUnlock(&g_modMutex);

    guestFilesystemClearSdStatCache();
    if (persistToConfig) {
        platform::SwitchSettings s = switchPlatformSettings();
        std::snprintf(s.activeCarMod, sizeof(s.activeCarMod), "%s", chosenId);
        updateSwitchPlatformSettings(s, true);
    }
    char details[128];
    std::snprintf(details, sizeof(details), "type=car active=%s",
                  chosenId[0] ? chosenId : "stock");
    appendGuestBootLine(kModLogPath, "mod-select", 0, 0, details);
    return true;
}

int modManagerTrackCount() {
    mutexLock(&g_modMutex);
    const int n = g_trackModCount;
    mutexUnlock(&g_modMutex);
    return n;
}

const InstalledModInfo* modManagerTrackAt(int index) {
    if (index < 0 || index >= g_trackModCount) return nullptr;
    return &g_trackMods[index];
}

int modManagerActiveTrackIndex() {
    mutexLock(&g_modMutex);
    const int idx = g_activeTrackIdx;
    mutexUnlock(&g_modMutex);
    return idx;
}

const InstalledModInfo* modManagerActiveTrack() {
    mutexLock(&g_modMutex);
    const InstalledModInfo* out =
        (g_activeTrackIdx >= 0 && g_activeTrackIdx < g_trackModCount)
            ? &g_trackMods[g_activeTrackIdx]
            : nullptr;
    mutexUnlock(&g_modMutex);
    return out;
}

bool modManagerSetActiveTrackIndex(int index, bool persistToConfig) {
    char chosenId[64]{};
    mutexLock(&g_modMutex);
    if (index < -1 || index >= g_trackModCount) {
        mutexUnlock(&g_modMutex);
        return false;
    }
    g_activeTrackIdx = index;
    if (index >= 0) {
        std::snprintf(chosenId, sizeof(chosenId), "%s", g_trackMods[index].id);
    }
    updateAtomicFlagsLocked();
    mutexUnlock(&g_modMutex);

    guestFilesystemClearSdStatCache();
    if (persistToConfig) {
        platform::SwitchSettings s = switchPlatformSettings();
        std::snprintf(s.activeTrackMod, sizeof(s.activeTrackMod), "%s", chosenId);
        updateSwitchPlatformSettings(s, true);
    }
    char details[128];
    std::snprintf(details, sizeof(details), "type=track active=%s",
                  chosenId[0] ? chosenId : "stock");
    appendGuestBootLine(kModLogPath, "mod-select", 0, 0, details);
    return true;
}

void modManagerSetTrackOverlayArmed(bool armed) {
    const bool prev = g_trackOverlayArmed.exchange(armed, std::memory_order_acq_rel);
    if (!armed) {
        g_trackOverlayLaunching.store(false, std::memory_order_release);
    }
    const bool carOn = g_carModActive.load(std::memory_order_acquire);
    const bool trkOn = g_trackModActive.load(std::memory_order_acquire);
    g_anyModActive.store(carOn || (trkOn && armed), std::memory_order_release);
    if (prev != armed) {
        guestFilesystemClearSdStatCache();
    }
}

bool modManagerTrackOverlayArmed() {
    return g_trackOverlayArmed.load(std::memory_order_acquire);
}

void modManagerSetTrackOverlayLaunching(bool launching) {
    g_trackOverlayLaunching.store(launching, std::memory_order_release);
}

void modManagerSetGuestGlobal(uintptr_t guestGlobalAddr) {
    if (guestGlobalAddr != 0) {
        g_guestGlobalAddr.store(guestGlobalAddr, std::memory_order_release);
    }
}

bool modManagerTryResolveOverlay(const char* relative, char* output,
                                 size_t outputSize) {
    if (relative == nullptr || output == nullptr || outputSize == 0) {
        return false;
    }
    if (!g_anyModActive.load(std::memory_order_acquire)) {
        return false;
    }

    // 1. Active AC Car Mod overlay: files/.depot/vehicles/<donor>/...
    if (g_carModActive.load(std::memory_order_acquire) &&
        startsWithNoCase(relative, "files/.depot/vehicles/")) {
        char root[256]{};
        char donor[64]{};
        char modId[96]{};
        mutexLock(&g_modMutex);
        if (g_activeCarIdx >= 0 && g_activeCarIdx < g_carModCount) {
            std::snprintf(root, sizeof(root), "%s", g_carMods[g_activeCarIdx].rootPath);
            std::snprintf(donor, sizeof(donor), "%s", g_carMods[g_activeCarIdx].donor);
            std::snprintf(modId, sizeof(modId), "%s", g_carMods[g_activeCarIdx].id);
        }
        mutexUnlock(&g_modMutex);

        if (root[0] != '\0') {
            const char* tail = relative + 22;  // after "files/.depot/vehicles/"
            // Fast donor prefix reject so unrelated vehicles never hit SD stat!
            if (donor[0] == '\0' || startsWithNoCase(tail, donor)) {
                auto tryCarRoot = [&](const char* baseDir) -> bool {
                    int n = std::snprintf(output, outputSize, "%s/files/.depot/vehicles/%s",
                                          baseDir, tail);
                    if (n > 0 && static_cast<size_t>(n) < outputSize && fileExistsHost(output)) {
                        return true;
                    }
                    // Handle "/Livery/" capitalization variance
                    const char* liv = std::strstr(tail, "/Livery/");
                    if (liv != nullptr) {
                        const size_t headLen = static_cast<size_t>(liv - tail);
                        n = std::snprintf(output, outputSize,
                                          "%s/files/.depot/vehicles/%.*s/livery/%s",
                                          baseDir, static_cast<int>(headLen), tail, liv + 8);
                        if (n > 0 && static_cast<size_t>(n) < outputSize && fileExistsHost(output)) {
                            return true;
                        }
                    }
                    return false;
                };
                // Priority 1: File-level SD hotfix patch (upgrades old DLC5/6 without 15GB redownload!)
                if (modId[0] != '\0' && g_hasSdHotfixCarDir.load(std::memory_order_acquire)) {
                    char hf[384];
                    std::snprintf(hf, sizeof(hf), "%s/%s", kSdHotfixCarModsDir, modId);
                    if (tryCarRoot(hf)) return true;
                }
                const bool rootIsSd = startsWithNoCase(root, "sdmc:/");
                if (rootIsSd && tryCarRoot(root)) return true;
                // Priority 1.5: File-level AOC Hotfix DLC (e.g. aoc10:/hotfix_mods/cars/) over older DLC5/6
                const int aocHfCars = g_aocHotfixCarDirCount.load(std::memory_order_acquire);
                if (modId[0] != '\0' && aocHfCars > 0) {
                    for (int i = 0; i < aocHfCars; ++i) {
                        char hf[384];
                        std::snprintf(hf, sizeof(hf), "%s/%s", g_aocHotfixCarDirs[i], modId);
                        if (tryCarRoot(hf)) return true;
                    }
                }
                // Priority 2: File-level Base NSP romfs:/hotfix_mods/ override over older AOC DLC5/6
                if (modId[0] != '\0' && g_hasRomfsHotfixCarDir.load(std::memory_order_acquire)) {
                    char hf[384];
                    std::snprintf(hf, sizeof(hf), "%s/%s", kRomfsHotfixCarModsDir, modId);
                    if (tryCarRoot(hf)) return true;
                }
                if (!rootIsSd && tryCarRoot(root)) return true;
                // Automatic universal livery fallback: any livery/*.dxt.dds.z -> livery/mod_ext.dxt.dds.z
                if (donor[0] != '\0' &&
                    (std::strstr(tail, "/livery/") != nullptr ||
                     std::strstr(tail, "/Livery/") != nullptr) &&
                    std::strstr(tail, ".dxt.dds.z") != nullptr) {
                    int n = std::snprintf(output, outputSize,
                                          "%s/files/.depot/vehicles/%s/livery/mod_ext.dxt.dds.z",
                                          root, donor);
                    if (n > 0 && static_cast<size_t>(n) < outputSize && fileExistsHost(output)) {
                        return true;
                    }
                }
            }
        }
    }

    // 2. Active AC Track Mod overlay: files/.depot/Tracks/<donor_folder>/... or files/.depot/gamemodes/<donor_evt>.evt
    // Strictly gated to explicit Custom Race / Time Trial sessions so RR3's
    // Brands Hatch Garage/Showroom stage and normal Career pre-race intros are
    // NEVER overridden by an AC track mod.
    if (g_trackModActive.load(std::memory_order_acquire) &&
        g_trackOverlayArmed.load(std::memory_order_acquire) &&
        (startsWithNoCase(relative, "files/.depot/tracks/") ||
         startsWithNoCase(relative, "files/.depot/gamemodes/"))) {
        // Real-time scene guard: switchScene(G, 3) writes sceneState=3 to
        // *(G + 448) at 0x13b6064 BEFORE loading Brands Hatch for MainMenu/Garage.
        // Only disarm when truly back in MainMenu (sc == 3) so intermediate loading
        // states (sc == 2 / sc == 0) NEVER strip an AC track's hatch.fmc mid-load!
        if (!g_trackOverlayLaunching.load(std::memory_order_acquire)) {
            const uintptr_t g = g_guestGlobalAddr.load(std::memory_order_acquire);
            if (g != 0) {
                const int32_t sc =
                    *reinterpret_cast<const int32_t*>(g + kModGuestSceneStateOff);
                if (sc == 3) {
                    g_trackOverlayArmed.store(false, std::memory_order_release);
                    g_anyModActive.store(g_carModActive.load(std::memory_order_acquire),
                                         std::memory_order_release);
                    output[0] = '\0';
                    return false;
                }
            }
        }
        char root[256]{};
        char donorFolder[64]{};
        char modId[96]{};
        mutexLock(&g_modMutex);
        if (g_activeTrackIdx >= 0 && g_activeTrackIdx < g_trackModCount) {
            std::snprintf(root, sizeof(root), "%s", g_trackMods[g_activeTrackIdx].rootPath);
            std::snprintf(donorFolder, sizeof(donorFolder), "%s",
                          g_trackMods[g_activeTrackIdx].donorFolder);
            std::snprintf(modId, sizeof(modId), "%s", g_trackMods[g_activeTrackIdx].id);
        }
        mutexUnlock(&g_modMutex);

        if (root[0] != '\0') {
            auto tryTrackRoot = [&](const char* baseDir) -> bool {
                if (startsWithNoCase(relative, "files/.depot/tracks/")) {
                    const char* tail = relative + 20;  // after "files/.depot/Tracks/"
                    if (donorFolder[0] == '\0' || startsWithNoCase(tail, donorFolder)) {
                        int n = std::snprintf(output, outputSize, "%s/files/.depot/Tracks/%s",
                                              baseDir, tail);
                        if (n > 0 && static_cast<size_t>(n) < outputSize && fileExistsHost(output)) {
                            return true;
                        }
                    }
                } else if (startsWithNoCase(relative, "files/.depot/gamemodes/")) {
                    const char* tail = relative + 23;
                    int n = std::snprintf(output, outputSize, "%s/files/.depot/gamemodes/%s",
                                          baseDir, tail);
                    if (n > 0 && static_cast<size_t>(n) < outputSize && fileExistsHost(output)) {
                        return true;
                    }
                }
                return false;
            };
            // Priority 1: File-level SD hotfix patch (upgrades all 305 tracks' FMCs over old DLC7/8/9!)
            if (modId[0] != '\0' && g_hasSdHotfixTrackDir.load(std::memory_order_acquire)) {
                char hf[384];
                std::snprintf(hf, sizeof(hf), "%s/%s", kSdHotfixTrackModsDir, modId);
                if (tryTrackRoot(hf)) return true;
            }
            const bool rootIsSd = startsWithNoCase(root, "sdmc:/");
            if (rootIsSd && tryTrackRoot(root)) return true;
            // Priority 1.5: File-level AOC Hotfix DLC (e.g. aoc10:/hotfix_mods/tracks/) over older DLC7/8/9
            const int aocHfTracks = g_aocHotfixTrackDirCount.load(std::memory_order_acquire);
            if (modId[0] != '\0' && aocHfTracks > 0) {
                for (int i = 0; i < aocHfTracks; ++i) {
                    char hf[384];
                    std::snprintf(hf, sizeof(hf), "%s/%s", g_aocHotfixTrackDirs[i], modId);
                    if (tryTrackRoot(hf)) return true;
                }
            }
            // Priority 2: File-level Base NSP romfs:/hotfix_mods/ override over older AOC DLC7/8/9
            if (modId[0] != '\0' && g_hasRomfsHotfixTrackDir.load(std::memory_order_acquire)) {
                char hf[384];
                std::snprintf(hf, sizeof(hf), "%s/%s", kRomfsHotfixTrackModsDir, modId);
                if (tryTrackRoot(hf)) return true;
            }
            if (!rootIsSd && tryTrackRoot(root)) return true;
        }
    }

    output[0] = '\0';
    return false;
}

bool modManagerResolveCarAuxFile(const InstalledModInfo* car, const char* relFile,
                                 char* output, size_t outputSize) {
    if (car == nullptr || relFile == nullptr || relFile[0] == '\0' ||
        output == nullptr || outputSize == 0) {
        return false;
    }
    auto tryDir = [&](const char* baseDir) -> bool {
        if (baseDir == nullptr || baseDir[0] == '\0') return false;
        const int n = std::snprintf(output, outputSize, "%s/%s", baseDir, relFile);
        return n > 0 && static_cast<size_t>(n) < outputSize && fileExistsHost(output);
    };
    if (car->id[0] != '\0' && g_hasSdHotfixCarDir.load(std::memory_order_acquire)) {
        char hf[384];
        std::snprintf(hf, sizeof(hf), "%s/%s", kSdHotfixCarModsDir, car->id);
        if (tryDir(hf)) return true;
    }
    const bool rootIsSd = startsWithNoCase(car->rootPath, "sdmc:/");
    if (rootIsSd && tryDir(car->rootPath)) return true;
    const int aocHfCars = g_aocHotfixCarDirCount.load(std::memory_order_acquire);
    if (car->id[0] != '\0' && aocHfCars > 0) {
        for (int i = 0; i < aocHfCars; ++i) {
            char hf[384];
            std::snprintf(hf, sizeof(hf), "%s/%s", g_aocHotfixCarDirs[i], car->id);
            if (tryDir(hf)) return true;
        }
    }
    if (car->id[0] != '\0' && g_hasRomfsHotfixCarDir.load(std::memory_order_acquire)) {
        char hf[384];
        std::snprintf(hf, sizeof(hf), "%s/%s", kRomfsHotfixCarModsDir, car->id);
        if (tryDir(hf)) return true;
    }
    if (!rootIsSd && tryDir(car->rootPath)) return true;
    output[0] = '\0';
    return false;
}

bool modManagerResolveTrackAuxFile(const InstalledModInfo* track, const char* relFile,
                                   char* output, size_t outputSize) {
    if (track == nullptr || relFile == nullptr || relFile[0] == '\0' ||
        output == nullptr || outputSize == 0) {
        return false;
    }
    auto tryDir = [&](const char* baseDir) -> bool {
        if (baseDir == nullptr || baseDir[0] == '\0') return false;
        const int n = std::snprintf(output, outputSize, "%s/%s", baseDir, relFile);
        return n > 0 && static_cast<size_t>(n) < outputSize && fileExistsHost(output);
    };
    if (track->id[0] != '\0' && g_hasSdHotfixTrackDir.load(std::memory_order_acquire)) {
        char hf[384];
        std::snprintf(hf, sizeof(hf), "%s/%s", kSdHotfixTrackModsDir, track->id);
        if (tryDir(hf)) return true;
    }
    const bool rootIsSd = startsWithNoCase(track->rootPath, "sdmc:/");
    if (rootIsSd && tryDir(track->rootPath)) return true;
    const int aocHfTracks = g_aocHotfixTrackDirCount.load(std::memory_order_acquire);
    if (track->id[0] != '\0' && aocHfTracks > 0) {
        for (int i = 0; i < aocHfTracks; ++i) {
            char hf[384];
            std::snprintf(hf, sizeof(hf), "%s/%s", g_aocHotfixTrackDirs[i], track->id);
            if (tryDir(hf)) return true;
        }
    }
    if (track->id[0] != '\0' && g_hasRomfsHotfixTrackDir.load(std::memory_order_acquire)) {
        char hf[384];
        std::snprintf(hf, sizeof(hf), "%s/%s", kRomfsHotfixTrackModsDir, track->id);
        if (tryDir(hf)) return true;
    }
    if (!rootIsSd && tryDir(track->rootPath)) return true;
    output[0] = '\0';
    return false;
}

}  // namespace rr3
