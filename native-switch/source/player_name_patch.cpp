#include "rr3/player_name_patch.hpp"

#include "rr3/elf_preflight.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/switch_platform.hpp"

#include <switch.h>

#include <cstdio>
#include <cstring>

extern "C" {
uint64_t g_rr3OrigMemberGetName = 0;
}

namespace rr3 {
namespace {

constexpr const char* kPatchLogPath =
    "sdmc:/switch/rr3-native-rehost.guest-view.log";

// Verified ELF VAs in reverse/native/arm64/libRealRacing3.so:
constexpr uint64_t kSocialOwnerGotElfVa = 0x1F6D5D0ULL;
constexpr uint64_t kSocialMediaVtableElfVa = 0x1F66DF8ULL;
constexpr uint64_t kMemberManagerVtableElfVa = 0x1F634B0ULL;
constexpr uint64_t kMemberGetNameElfVa = 0x1CAF450ULL;
constexpr uint64_t kGuestOperatorNewGotElfVa = 0x1F7E8B0ULL;

constexpr uintptr_t kOwnerSocialMediaOff = 0x28ULL;
constexpr uintptr_t kSocialMediaMemberMgrOff = 0x80ULL;
constexpr size_t kMemberVtableSlotCount = 14;  // +0 .. +104 (14 * 8 bytes)
constexpr size_t kMemberVtableSlotGetName = 6; // +48 bytes

Mutex g_nameMutex = 0;
char g_customPlayerName[64]{};

// [0] = offset_to_top (-16), [1] = typeinfo* (-8), [2..15] = virtual slots 0..13
uintptr_t g_customMemberVtable[2 + kMemberVtableSlotCount]{};

bool queryGuestMemoryPerm(uintptr_t address, size_t size, u32 requiredPerm) {
    if (address == 0 || size == 0 || address > UINTPTR_MAX - size) {
        return false;
    }
    uintptr_t cursor = address;
    const uintptr_t end = address + size;
    while (cursor < end) {
        MemoryInfo info{};
        u32 pageInfo = 0;
        if (R_FAILED(svcQueryMemory(&info, &pageInfo,
                                    static_cast<u64>(cursor)))) {
            return false;
        }
        if (info.type == MemType_Unmapped ||
            (info.perm & requiredPerm) != requiredPerm ||
            info.addr + info.size <= cursor) {
            return false;
        }
        const uintptr_t segEnd = static_cast<uintptr_t>(info.addr + info.size);
        if (segEnd >= end) {
            return true;
        }
        cursor = segEnd;
    }
    return true;
}

using GuestAllocFn = void* (*)(size_t);

GuestAllocFn resolveGuestOperatorNew(uintptr_t bias) {
    const uintptr_t gotSlot = bias + kGuestOperatorNewGotElfVa;
    if (!queryGuestMemoryPerm(gotSlot, sizeof(uintptr_t), Perm_R)) {
        return nullptr;
    }
    const uintptr_t fnAddr = *reinterpret_cast<const uintptr_t*>(gotSlot);
    if (fnAddr == 0 || !queryGuestMemoryPerm(fnAddr, sizeof(uint32_t), Perm_Rx)) {
        return nullptr;
    }
    return reinterpret_cast<GuestAllocFn>(fnAddr);
}

void writeLibcxxShortString(uint8_t* outBytes, const char* text, size_t len) {
    std::memset(outBytes, 0, 24);
    outBytes[0] = static_cast<uint8_t>(len << 1);
    if (len > 0) {
        std::memcpy(outBytes + 1, text, len);
    }
    outBytes[1 + len] = '\0';
}

}  // namespace

void setCustomPlayerName(const char* utf8Name) {
    char clean[sizeof(g_customPlayerName)]{};
    platform::sanitizePlayerName(utf8Name, clean, sizeof(clean));
    mutexLock(&g_nameMutex);
    std::memcpy(g_customPlayerName, clean, sizeof(g_customPlayerName));
    mutexUnlock(&g_nameMutex);
}

void getCustomPlayerName(char* outBuf, size_t outSize) {
    if (outBuf == nullptr || outSize == 0) {
        return;
    }
    mutexLock(&g_nameMutex);
    std::snprintf(outBuf, outSize, "%s", g_customPlayerName);
    mutexUnlock(&g_nameMutex);
}

bool ensureMemberNameHookInstalled() {
    if (!loaderMainImageMapped()) {
        return false;
    }
    const uintptr_t bias = resolveMainImageLoadBias();
    if (bias == 0) {
        return false;
    }

    const uintptr_t gotSlot = bias + kSocialOwnerGotElfVa;
    if (!queryGuestMemoryPerm(gotSlot, sizeof(uintptr_t), Perm_R)) {
        return false;
    }
    const uintptr_t ppOwner = *reinterpret_cast<const uintptr_t*>(gotSlot);
    if (!queryGuestMemoryPerm(ppOwner, sizeof(uintptr_t), Perm_R)) {
        return false;
    }
    const uintptr_t owner = *reinterpret_cast<const uintptr_t*>(ppOwner);
    if (!queryGuestMemoryPerm(owner + kOwnerSocialMediaOff, sizeof(uintptr_t),
                              Perm_R)) {
        return false;
    }
    const uintptr_t socialMedia =
        *reinterpret_cast<const uintptr_t*>(owner + kOwnerSocialMediaOff);
    if (!queryGuestMemoryPerm(socialMedia, kSocialMediaMemberMgrOff + 16,
                              Perm_Rw)) {
        return false;
    }
    const uintptr_t socialVt = *reinterpret_cast<const uintptr_t*>(socialMedia);
    if (socialVt != bias + kSocialMediaVtableElfVa) {
        return false;
    }

    const uintptr_t memberMgr = socialMedia + kSocialMediaMemberMgrOff;
    const uintptr_t curMemberVt =
        __atomic_load_n(reinterpret_cast<const uintptr_t*>(memberMgr),
                        __ATOMIC_ACQUIRE);
    const uintptr_t hookVtPtr =
        reinterpret_cast<uintptr_t>(&g_customMemberVtable[2]);
    if (curMemberVt == hookVtPtr) {
        return true;
    }

    const uintptr_t origMemberVt = bias + kMemberManagerVtableElfVa;
    if (curMemberVt != origMemberVt) {
        return false;
    }
    if (!queryGuestMemoryPerm(origMemberVt - 16,
                              (2 + kMemberVtableSlotCount) * sizeof(uintptr_t),
                              Perm_R)) {
        return false;
    }

    const uintptr_t* srcVt =
        reinterpret_cast<const uintptr_t*>(origMemberVt - 16);
    const uintptr_t origSlotFn = srcVt[2 + kMemberVtableSlotGetName];
    if (origSlotFn != bias + kMemberGetNameElfVa) {
        return false;
    }

    std::memcpy(g_customMemberVtable, srcVt,
                (2 + kMemberVtableSlotCount) * sizeof(uintptr_t));
    __atomic_store_n(&g_rr3OrigMemberGetName,
                     static_cast<uint64_t>(origSlotFn), __ATOMIC_RELEASE);
    g_customMemberVtable[2 + kMemberVtableSlotGetName] =
        reinterpret_cast<uintptr_t>(&rr3MemberGetNameTrampoline);
    __atomic_store_n(reinterpret_cast<uintptr_t*>(memberMgr), hookVtPtr,
                     __ATOMIC_RELEASE);

    static bool s_loggedHook = false;
    if (!s_loggedHook) {
        s_loggedHook = true;
        char current[64]{};
        getCustomPlayerName(current, sizeof(current));
        char diag[192];
        std::snprintf(diag, sizeof(diag),
                      "member=0x%llx orig_fn=0x%llx name_len=%u",
                      static_cast<unsigned long long>(memberMgr),
                      static_cast<unsigned long long>(origSlotFn),
                      static_cast<unsigned>(std::strlen(current)));
        appendGuestBootLine(kPatchLogPath, "player-name-hook-installed", 0, 1,
                            diag);
    }
    return true;
}

}  // namespace rr3

extern "C" bool rr3TryFillCustomMemberName(void* outStdString) {
    if (outStdString == nullptr) {
        return false;
    }
    char name[64]{};
    rr3::getCustomPlayerName(name, sizeof(name));
    const size_t len = std::strlen(name);
    if (len == 0) {
        return false;
    }

    auto* outBytes = static_cast<uint8_t*>(outStdString);
    if (len <= 22) {
        rr3::writeLibcxxShortString(outBytes, name, len);
        return true;
    }

    const uintptr_t bias = rr3::resolveMainImageLoadBias();
    auto allocGuest =
        (bias != 0) ? rr3::resolveGuestOperatorNew(bias) : nullptr;
    const size_t cap = (len + 16u) & ~size_t{15u};
    void* heapBuf = (allocGuest != nullptr) ? allocGuest(cap) : nullptr;
    if (heapBuf == nullptr) {
        char shortBuf[24]{};
        const size_t shortLen =
            rr3::platform::sanitizePlayerName(name, shortBuf, 23);
        rr3::writeLibcxxShortString(outBytes, shortBuf, shortLen);
        return true;
    }

    auto* dst = static_cast<char*>(heapBuf);
    std::memcpy(dst, name, len);
    dst[len] = '\0';

    auto* words = static_cast<uint64_t*>(outStdString);
    words[0] = static_cast<uint64_t>(cap) | 1ULL;
    words[1] = static_cast<uint64_t>(len);
    words[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(heapBuf));
    return true;
}
