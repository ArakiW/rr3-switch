#include "rr3/aoc_mounts.hpp"

#include "rr3/recovery_guard.hpp"

#include <switch.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

namespace rr3 {
namespace {

constexpr const char* kFallbackEmbeddedRoot = "romfs:/rr3data";
constexpr const char* kAocLogPath = "sdmc:/switch/rr3-native-rehost.guest-view.log";
constexpr int kMaxVehIndexEntries = 2048;

struct MountedAoc {
    int slot = 0;            // 1..16 (TitleID = baseTitleId + slot)
    uint64_t titleId = 0;
    uint64_t romfsSize = 0;
    int vehIndexed = 0;
    char devName[16]{};      // "aoc01"
    char prefix[20]{};       // "aoc01:"
    char rr3DataRoot[32]{};  // "aoc01:/rr3data"
};

struct VehIndexEntry {
    char subdirLower[80]{};
    const char* rr3DataRoot = nullptr;
    int slot = 0;
};

Mutex g_aocMutex = 0;
bool g_aocInitialized = false;
uint64_t g_aocBaseTitleId = kAocBaseTitleId;
uint64_t g_aocFingerprint = 0;
MountedAoc g_mounted[kMaxAocMounts]{};
int g_mountedCount = 0;

// Ordered highest-slot-first so higher hotfix/update AOCs take precedence
// while falling back cleanly to lower slots when a hotfix only ships partial files.
const char* g_tracksRoots[kMaxAocMounts]{};
int g_tracksRootCount = 0;
const char* g_guiRoots[kMaxAocMounts]{};
int g_guiRootCount = 0;
VehIndexEntry g_vehIndex[kMaxVehIndexEntries]{};
int g_vehIndexCount = 0;

bool startsWithNoCase(const char* s, const char* prefix) {
    if (s == nullptr || prefix == nullptr) return false;
    while (*prefix != '\0') {
        if (*s == '\0') return false;
        if (std::tolower(static_cast<unsigned char>(*s)) !=
            std::tolower(static_cast<unsigned char>(*prefix))) {
            return false;
        }
        ++s;
        ++prefix;
    }
    return true;
}

bool dirExists(const char* path) {
    struct stat st{};
    return path != nullptr && ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

struct AocPathProbeEntry {
    uint64_t hash{0};
    uint8_t state{0};  // 0 = empty, 1 = exists, 2 = missing
    char path[256]{};
};
constexpr size_t kAocPathProbeSlots = 2048;  // power of two
Mutex g_aocProbeMutex = 0;
AocPathProbeEntry g_aocPathProbeCache[kAocPathProbeSlots]{};

uint64_t hashAocProbePath(const char* str) {
    uint64_t h = 1469598103934665603ULL;
    for (const char* p = str; *p != '\0'; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

bool pathExists(const char* path) {
    if (path == nullptr || path[0] == '\0') return false;
    const size_t len = std::strlen(path);
    if (len >= sizeof(AocPathProbeEntry::path)) {
        struct stat st{};
        return ::stat(path, &st) == 0;
    }
    const uint64_t h = hashAocProbePath(path);
    const size_t slot = static_cast<size_t>(h & (kAocPathProbeSlots - 1u));
    mutexLock(&g_aocProbeMutex);
    const AocPathProbeEntry& e = g_aocPathProbeCache[slot];
    if (e.state != 0 && e.hash == h && std::strcmp(e.path, path) == 0) {
        const bool ok = (e.state == 1);
        mutexUnlock(&g_aocProbeMutex);
        return ok;
    }
    mutexUnlock(&g_aocProbeMutex);
    struct stat st{};
    const bool ok = (::stat(path, &st) == 0);
    mutexLock(&g_aocProbeMutex);
    AocPathProbeEntry& w = g_aocPathProbeCache[slot];
    w.hash = h;
    std::memcpy(w.path, path, len + 1);
    w.state = ok ? 1 : 2;
    mutexUnlock(&g_aocProbeMutex);
    return ok;
}

void mixFnvU64(uint64_t& h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
}

Result aocPrepareSlot(Service* aocSrv, s32 index) {
    if (aocSrv == nullptr || !serviceIsActive(aocSrv)) {
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }
    // aoc:u Command 7 = PrepareAddOnContent(s32 index, u64 pid_placeholder, pid)
    struct {
        s32 index;
        u32 pad;
        u64 pidPlaceholder;
    } in = {index, 0, 0};
    SfDispatchParams p{};
    p.in_send_pid = true;
    return serviceDispatchImpl(aocSrv, 7, &in, sizeof(in), nullptr, 0, p);
}

Result aocNotifyMount(Service* aocSrv, u64 tid) {
    if (aocSrv == nullptr || !serviceIsActive(aocSrv)) {
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }
    // aoc:u Command 11 = NotifyMountAddOnContent(u64 tid, u64 pid_placeholder, pid)
    struct {
        u64 tid;
        u64 pidPlaceholder;
    } in = {tid, 0};
    SfDispatchParams p{};
    p.in_send_pid = true;
    return serviceDispatchImpl(aocSrv, 11, &in, sizeof(in), nullptr, 0, p);
}

Result tryMountOneAoc(uint64_t tid, const char* devName, bool aocConfirmedPresent,
                      int* outMethod, NcmStorageId* outStorage,
                      Result* outNandRc, Result* outSdRc,
                      Result* outNoneRc, Result* outAnyRc) {
    // Use fsp-srv OpenDataStorageByDataId (cmd 202):
    //   1. BuiltInUser(4) FIRST: works on Switch internal NAND AND on Eden/Yuzu/Ryujinx.
    //   2. SdCard(5) -> None(0) -> Any(6) when aoc:u confirmed this DLC is installed
    //      (covers real Switch SD installs and firmware variants).
    if (outNandRc) *outNandRc = 0;
    if (outSdRc) *outSdRc = 0;
    if (outNoneRc) *outNoneRc = 0;
    if (outAnyRc) *outAnyRc = 0;
    if (outStorage) *outStorage = NcmStorageId_None;

    Result rcNand = romfsMountFromDataArchive(tid, NcmStorageId_BuiltInUser, devName);
    if (outNandRc) *outNandRc = rcNand;
    if (R_SUCCEEDED(rcNand)) {
        if (outMethod) *outMethod = static_cast<int>(NcmStorageId_BuiltInUser);
        if (outStorage) *outStorage = NcmStorageId_BuiltInUser;
        return 0;
    }

    if (!aocConfirmedPresent) {
        return rcNand;
    }

    Result rcSd = romfsMountFromDataArchive(tid, NcmStorageId_SdCard, devName);
    if (outSdRc) *outSdRc = rcSd;
    if (R_SUCCEEDED(rcSd)) {
        if (outMethod) *outMethod = static_cast<int>(NcmStorageId_SdCard);
        if (outStorage) *outStorage = NcmStorageId_SdCard;
        return 0;
    }

    Result rcNone = romfsMountFromDataArchive(tid, NcmStorageId_None, devName);
    if (outNoneRc) *outNoneRc = rcNone;
    if (R_SUCCEEDED(rcNone)) {
        if (outMethod) *outMethod = static_cast<int>(NcmStorageId_None);
        if (outStorage) *outStorage = NcmStorageId_None;
        return 0;
    }

    Result rcAny = romfsMountFromDataArchive(tid, NcmStorageId_Any, devName);
    if (outAnyRc) *outAnyRc = rcAny;
    if (R_SUCCEEDED(rcAny)) {
        if (outMethod) *outMethod = static_cast<int>(NcmStorageId_Any);
        if (outStorage) *outStorage = NcmStorageId_Any;
        return 0;
    }

    return rcAny;
}

void indexAocDataLocked(MountedAoc& aoc) {
    char probe[128]{};

    std::snprintf(probe, sizeof(probe), "%s/files/.depot/Tracks", aoc.rr3DataRoot);
    if (dirExists(probe) && g_tracksRootCount < kMaxAocMounts) {
        g_tracksRoots[g_tracksRootCount++] = aoc.rr3DataRoot;
    }

    std::snprintf(probe, sizeof(probe), "%s/files/.depot/gui_assets", aoc.rr3DataRoot);
    if (dirExists(probe) && g_guiRootCount < kMaxAocMounts) {
        g_guiRoots[g_guiRootCount++] = aoc.rr3DataRoot;
    }

    int vehCount = 0;
    std::snprintf(probe, sizeof(probe), "%s/files/.depot/vehicles", aoc.rr3DataRoot);
    DIR* dir = ::opendir(probe);
    if (dir != nullptr) {
        struct dirent* ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr && g_vehIndexCount < kMaxVehIndexEntries) {
            if (ent->d_name[0] == '.') continue;
            VehIndexEntry& e = g_vehIndex[g_vehIndexCount];
            size_t len = 0;
            for (; ent->d_name[len] != '\0' && len + 1 < sizeof(e.subdirLower); ++len) {
                e.subdirLower[len] = static_cast<char>(
                    std::tolower(static_cast<unsigned char>(ent->d_name[len])));
            }
            e.subdirLower[len] = '\0';
            e.rr3DataRoot = aoc.rr3DataRoot;
            e.slot = aoc.slot;
            ++g_vehIndexCount;
            ++vehCount;
        }
        ::closedir(dir);
    }
    aoc.vehIndexed = vehCount;
}

bool queryAocServiceList(Service* aocSrv, int* outReportedCount, u32* outIndices,
                         int maxIndices, int* outListedCount, uint64_t* outBaseId,
                         Result* outRcCnt, Result* outRcList, Result* outRcBase) {
    if (outReportedCount) *outReportedCount = -1;
    if (outListedCount) *outListedCount = 0;
    if (outBaseId) *outBaseId = kAocBaseTitleId;
    if (outRcCnt) *outRcCnt = 0;
    if (outRcList) *outRcList = 0;
    if (outRcBase) *outRcBase = 0;
    if (aocSrv == nullptr || !serviceIsActive(aocSrv)) {
        return false;
    }

    // aoc:u Command 5 = GetAddOnContentBaseId(u64 pid_placeholder, pid) -> u64 base_id
    {
        u64 pidPlaceholder = 0;
        u64 baseId = 0;
        SfDispatchParams pBase{};
        pBase.in_send_pid = true;
        const Result rcBase = serviceDispatchImpl(aocSrv, 5, &pidPlaceholder,
                                                  sizeof(pidPlaceholder),
                                                  &baseId, sizeof(baseId), pBase);
        if (outRcBase) *outRcBase = rcBase;
        if (R_SUCCEEDED(rcBase) && baseId != 0 && outBaseId) {
            *outBaseId = baseId;
        }
    }

    // aoc:u Command 2 = CountAddOnContent(u64 pid_placeholder, pid) -> u32 count
    u64 pidPlaceholder = 0;
    u32 cnt = 0;
    SfDispatchParams pCount{};
    pCount.in_send_pid = true;
    Result rcCnt = serviceDispatchImpl(aocSrv, 2, &pidPlaceholder, sizeof(pidPlaceholder),
                                       &cnt, sizeof(cnt), pCount);
    if (outRcCnt) *outRcCnt = rcCnt;
    if (R_SUCCEEDED(rcCnt) && outReportedCount) {
        *outReportedCount = static_cast<int>(cnt);
    }

    // aoc:u Command 3 = ListAddOnContent(u32 offset, u32 count, u64 pid_placeholder, pid)
    //                   -> (u32 out_count, buffer<u32, 6> out_indices)
    if (R_SUCCEEDED(rcCnt) && cnt > 0 && outIndices != nullptr && maxIndices > 0) {
        struct {
            u32 offset;
            u32 count;
            u64 pidPlaceholder;
        } in = {0, static_cast<u32>(maxIndices), 0};
        u32 listed = 0;
        SfDispatchParams pList{};
        pList.buffer_attrs.attr0 = SfBufferAttr_HipcMapAlias | SfBufferAttr_Out;
        pList.buffers[0].ptr = outIndices;
        pList.buffers[0].size = sizeof(u32) * static_cast<size_t>(maxIndices);
        pList.in_send_pid = true;
        Result rcList = serviceDispatchImpl(aocSrv, 3, &in, sizeof(in), &listed, sizeof(listed),
                                            pList);
        if (outRcList) *outRcList = rcList;
        if (R_SUCCEEDED(rcList) && outListedCount) {
            if (static_cast<int>(listed) > maxIndices) listed = static_cast<u32>(maxIndices);
            *outListedCount = static_cast<int>(listed);
        }
    }

    return R_SUCCEEDED(rcCnt);
}

}  // namespace

void aocMountsInit() {
    mutexLock(&g_aocMutex);
    if (g_aocInitialized) {
        mutexUnlock(&g_aocMutex);
        return;
    }
    g_aocInitialized = true;
    g_mountedCount = 0;
    g_tracksRootCount = 0;
    g_guiRootCount = 0;
    g_vehIndexCount = 0;
    g_aocBaseTitleId = kAocBaseTitleId;
    g_aocFingerprint = 0;

    Service aocSrv{};
    const bool haveAocSrv = R_SUCCEEDED(smGetService(&aocSrv, "aoc:u"));

    int aocServiceCnt = -1;
    int listedCnt = 0;
    u32 listedIndices[kMaxAocMounts]{};
    Result rcCnt = 0;
    Result rcList = 0;
    Result rcBase = 0;
    const bool aocOk = haveAocSrv && queryAocServiceList(
        &aocSrv, &aocServiceCnt, listedIndices, kMaxAocMounts, &listedCnt,
        &g_aocBaseTitleId, &rcCnt, &rcList, &rcBase);

    char slotSummary[192]{};
    size_t sumPos = 0;
    char failLog[256]{};
    size_t failPos = 0;
    Result firstNandRc = 0;
    Result firstSdRc = 0;
    Result firstNoneRc = 0;
    Result firstAnyRc = 0;
    bool capturedFirst = false;

    auto mountSlot = [&](int slot, bool confirmedPresent) {
        if (slot <= 0 || slot >= 0x1000 || g_mountedCount >= kMaxAocMounts) return;
        const uint64_t tid = g_aocBaseTitleId + static_cast<uint64_t>(slot);
        char dev[16]{};
        std::snprintf(dev, sizeof(dev), "aoc%02d", slot);

        // Official HOS sequence: PrepareAddOnContent (cmd 7) BEFORE mount.
        // Failure is treated as a non-fatal warning so emulators that stub cmd 7 still mount.
        Result prepRc = 0;
        if (haveAocSrv) {
            prepRc = aocPrepareSlot(&aocSrv, static_cast<s32>(slot));
        }

        int method = -1;
        NcmStorageId chosenStorage = NcmStorageId_None;
        Result nandRc = 0;
        Result sdRc = 0;
        Result noneRc = 0;
        Result anyRc = 0;
        if (R_SUCCEEDED(tryMountOneAoc(tid, dev, confirmedPresent, &method, &chosenStorage,
                                       &nandRc, &sdRc, &noneRc, &anyRc))) {
            MountedAoc& m = g_mounted[g_mountedCount++];
            m.slot = slot;
            m.titleId = tid;
            m.romfsSize = 0;
            std::snprintf(m.devName, sizeof(m.devName), "%s", dev);
            std::snprintf(m.prefix, sizeof(m.prefix), "%s:", dev);
            std::snprintf(m.rr3DataRoot, sizeof(m.rr3DataRoot), "%s:/rr3data", dev);

            // Capture RomFS byte size for boot-cache key fingerprinting using the
            // exact storageId that just succeeded.
            FsStorage dataSt{};
            if (R_SUCCEEDED(fsOpenDataStorageByDataId(&dataSt, tid, chosenStorage))) {
                s64 sz = 0;
                if (R_SUCCEEDED(fsStorageGetSize(&dataSt, &sz)) && sz > 0) {
                    m.romfsSize = static_cast<uint64_t>(sz);
                }
                fsStorageClose(&dataSt);
            }

            // Official HOS sequence: NotifyMountAddOnContent (cmd 11) after mount (non-fatal).
            if (haveAocSrv) {
                (void)aocNotifyMount(&aocSrv, tid);
            }

            indexAocDataLocked(m);

            if (sumPos + 20 < sizeof(slotSummary)) {
                sumPos += static_cast<size_t>(std::snprintf(
                    slotSummary + sumPos, sizeof(slotSummary) - sumPos,
                    "%s%d(m%d%s)", (sumPos > 0 ? "," : ""), slot, method,
                    R_FAILED(prepRc) ? ",pw" : ""));
            }
        } else if (failPos + 64 < sizeof(failLog)) {
            failPos += static_cast<size_t>(std::snprintf(
                failLog + failPos, sizeof(failLog) - failPos,
                "%ss%d(p=0x%x,n=0x%x,sd=0x%x,no=0x%x,a=0x%x)",
                (failPos > 0 ? ";" : ""), slot,
                static_cast<unsigned>(prepRc),
                static_cast<unsigned>(nandRc),
                static_cast<unsigned>(sdRc),
                static_cast<unsigned>(noneRc),
                static_cast<unsigned>(anyRc)));
        }
        if (!capturedFirst) {
            capturedFirst = true;
            firstNandRc = nandRc;
            firstSdRc = sdRc;
            firstNoneRc = noneRc;
            firstAnyRc = anyRc;
        }
    };

    if (aocOk && listedCnt > 0) {
        // Official Switch & emulator path: mount ONLY the exact DLCs reported by aoc:u
        // ListAddOnContent. Mount in DESCENDING slot order (highest slot first) so
        // higher hotfix/update AOCs override lower slots while falling back cleanly
        // when a hotfix only contains partial files.
        std::sort(listedIndices, listedIndices + listedCnt,
                  [](u32 a, u32 b) { return a > b; });
        for (int i = 0; i < listedCnt; ++i) {
            mountSlot(static_cast<int>(listedIndices[i]), true);
        }
    }

    if (haveAocSrv) {
        serviceClose(&aocSrv);
    }

    if (g_vehIndexCount > 1) {
        // Sort by (subdirLower ASC, slot DESC) so binary search finds all AOCs
        // containing a vehicle subdir in highest-slot-first precedence order.
        std::sort(g_vehIndex, g_vehIndex + g_vehIndexCount,
                  [](const VehIndexEntry& a, const VehIndexEntry& b) {
                      const int cmp = std::strcmp(a.subdirLower, b.subdirLower);
                      if (cmp != 0) return cmp < 0;
                      return a.slot > b.slot;
                  });
    }

    // Build deterministic fingerprint mixing mounted AOC slot IDs, Title IDs,
    // RomFS sizes, and indexed counts for computeBootCacheKey().
    uint64_t fp = 14695981039346656037ULL;
    mixFnvU64(fp, g_aocBaseTitleId);
    mixFnvU64(fp, static_cast<uint64_t>(g_mountedCount));
    for (int i = 0; i < g_mountedCount; ++i) {
        mixFnvU64(fp, static_cast<uint64_t>(g_mounted[i].slot));
        mixFnvU64(fp, g_mounted[i].titleId);
        mixFnvU64(fp, g_mounted[i].romfsSize);
        mixFnvU64(fp, static_cast<uint64_t>(g_mounted[i].vehIndexed));
    }
    mixFnvU64(fp, static_cast<uint64_t>(g_tracksRootCount));
    mixFnvU64(fp, static_cast<uint64_t>(g_guiRootCount));
    mixFnvU64(fp, static_cast<uint64_t>(g_vehIndexCount));
    g_aocFingerprint = (fp == 0 ? 1ULL : fp);

    char details[512]{};
    std::snprintf(details, sizeof(details),
                  "mounted=%d aoc_u_cnt=%d listed=%d base=0x%llx rc_cnt=0x%x rc_list=0x%x rc_base=0x%x "
                  "first_nand=0x%x first_sd=0x%x first_none=0x%x first_any=0x%x "
                  "slots=[%s] fails=[%s] tracks=%s(%d) gui=%s(%d) veh_indexed=%d fp=0x%llx",
                  g_mountedCount, aocServiceCnt, listedCnt,
                  static_cast<unsigned long long>(g_aocBaseTitleId),
                  static_cast<unsigned>(rcCnt), static_cast<unsigned>(rcList),
                  static_cast<unsigned>(rcBase),
                  static_cast<unsigned>(firstNandRc), static_cast<unsigned>(firstSdRc),
                  static_cast<unsigned>(firstNoneRc), static_cast<unsigned>(firstAnyRc),
                  slotSummary, failLog,
                  (g_tracksRootCount > 0 ? g_tracksRoots[0] : "romfs"), g_tracksRootCount,
                  (g_guiRootCount > 0 ? g_guiRoots[0] : "romfs"), g_guiRootCount,
                  g_vehIndexCount,
                  static_cast<unsigned long long>(g_aocFingerprint));
    mutexUnlock(&g_aocMutex);

    appendGuestBootLine(kAocLogPath, "aoc-mounts", 0, static_cast<uint32_t>(g_mountedCount),
                        details);
}

int aocMountedCount() {
    return g_mountedCount;
}

const char* aocMountPrefixAt(int index) {
    if (index < 0 || index >= g_mountedCount) return nullptr;
    return g_mounted[index].prefix;
}

uint64_t aocMountsFingerprint() {
    return g_aocFingerprint;
}

const char* aocResolveEmbeddedDataRoot(const char* relative) {
    if (relative == nullptr || g_mountedCount == 0) {
        return kFallbackEmbeddedRoot;
    }

    if (g_tracksRootCount > 0 &&
        (startsWithNoCase(relative, "files/.depot/tracks/") ||
         startsWithNoCase(relative, "files/.depot/tracks"))) {
        const char c = relative[19];
        if (c == '/' || c == '\0') {
            if (g_tracksRootCount == 1 || c == '\0' || relative[20] == '\0') {
                return g_tracksRoots[0];
            }
            char probe[0x400]{};
            for (int i = 0; i < g_tracksRootCount; ++i) {
                const int n = std::snprintf(probe, sizeof(probe), "%s/%s",
                                            g_tracksRoots[i], relative);
                if (n > 0 && static_cast<size_t>(n) < sizeof(probe) && pathExists(probe)) {
                    return g_tracksRoots[i];
                }
            }
            return g_tracksRoots[g_tracksRootCount - 1];
        }
    }

    if (g_guiRootCount > 0 &&
        (startsWithNoCase(relative, "files/.depot/gui_assets/") ||
         startsWithNoCase(relative, "files/.depot/gui_assets"))) {
        const char c = relative[23];
        if (c == '/' || c == '\0') {
            if (g_guiRootCount == 1 || c == '\0' || relative[24] == '\0') {
                return g_guiRoots[0];
            }
            char probe[0x400]{};
            for (int i = 0; i < g_guiRootCount; ++i) {
                const int n = std::snprintf(probe, sizeof(probe), "%s/%s",
                                            g_guiRoots[i], relative);
                if (n > 0 && static_cast<size_t>(n) < sizeof(probe) && pathExists(probe)) {
                    return g_guiRoots[i];
                }
            }
            return g_guiRoots[g_guiRootCount - 1];
        }
    }

    if (g_vehIndexCount > 0 && startsWithNoCase(relative, "files/.depot/vehicles/")) {
        const char* sub = relative + 22;
        char key[80]{};
        size_t len = 0;
        while (sub[len] != '\0' && sub[len] != '/' && len + 1 < sizeof(key)) {
            key[len] = static_cast<char>(std::tolower(static_cast<unsigned char>(sub[len])));
            ++len;
        }
        key[len] = '\0';
        if (len > 0) {
            int lo = 0;
            int hi = g_vehIndexCount;
            while (lo < hi) {
                const int mid = lo + ((hi - lo) >> 1);
                if (std::strcmp(g_vehIndex[mid].subdirLower, key) < 0) lo = mid + 1;
                else hi = mid;
            }
            if (lo < g_vehIndexCount && std::strcmp(g_vehIndex[lo].subdirLower, key) == 0) {
                int end = lo + 1;
                while (end < g_vehIndexCount &&
                       std::strcmp(g_vehIndex[end].subdirLower, key) == 0) {
                    ++end;
                }
                if (end - lo == 1 || sub[len] == '\0' || sub[len + 1] == '\0') {
                    return g_vehIndex[lo].rr3DataRoot;
                }
                char probe[0x400]{};
                for (int i = lo; i < end; ++i) {
                    const int n = std::snprintf(probe, sizeof(probe), "%s/%s",
                                                g_vehIndex[i].rr3DataRoot, relative);
                    if (n > 0 && static_cast<size_t>(n) < sizeof(probe) && pathExists(probe)) {
                        return g_vehIndex[i].rr3DataRoot;
                    }
                }
                return g_vehIndex[end - 1].rr3DataRoot;
            }
        }
    }

    return kFallbackEmbeddedRoot;
}

}  // namespace rr3
