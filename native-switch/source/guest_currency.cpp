#include "rr3/guest_currency.hpp"

#include "rr3/cas_sharpen.hpp"
#include "rr3/elf_preflight.hpp"
#include "rr3/gfx_backend.hpp"
#include "rr3/guest_filesystem.hpp"
#include "rr3/guest_view_trace.hpp"
#include "rr3/mod_i18n_catalog.hpp"
#include "rr3/mod_manager.hpp"
#include "rr3/player_name_patch.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/stock_track_layouts.hpp"
#include "rr3/switch_platform.hpp"
#include "rr3/switch_recorder.hpp"
#include "rr3/timetrial_mode.hpp"
#include "rr3/ui_control_probe.hpp"
#include "rr3/version.hpp"

#include <GLES2/gl2.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <png.h>
#include <switch.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace rr3 {
namespace {

constexpr const char* kMoneyConfigPath =
    "sdmc:/switch/rr3-native-rehost/rr3-money.txt";
constexpr const char* kMoneyLogPath =
    "sdmc:/switch/rr3-native-rehost.guest-view.log";

// Verified ELF virtual addresses in libRealRacing3.so (AArch64):
constexpr uint64_t kGetPlayerProfileElfVa = 0x10AB9A8ULL;
constexpr uint64_t kCurrencyGetBalanceElfVa = 0x9D0ACCULL;
constexpr uint64_t kCurrencyAccountAddElfVa = 0x9CE3F0ULL;
constexpr uint64_t kCurrencyAccountSubElfVa = 0x9CE6DCULL;
constexpr uint64_t kCurrencyAccountResetDailyElfVa = 0x9CEA68ULL;
constexpr uint64_t kSaveGameMgrGotElfVa = 0x1F6D818ULL;
constexpr uint64_t kSaveGameMgrMarkDirtyElfVa = 0x13A14B8ULL;
constexpr uint64_t kSaveGameMgrUpdateElfVa = 0x13A1E20ULL;

// Verified DriverLevel / Fame VAs (PlayerProfile + 0x88):
constexpr uintptr_t kProfileDriverLevelOff = 0x88ULL;
constexpr uint64_t kDriverLevelGetFameElfVa = 0xD20D98ULL;
constexpr uint64_t kDriverLevelAddFameElfVa = 0xD20700ULL;

// Verified SimRig / eSports Manual Sequential Transmission Tweakable VAs:
constexpr uint64_t kTweakablesGotElfVa = 0x1F6D670ULL;
constexpr uint64_t kSetTweakableIntElfVa = 0x1460C48ULL;
constexpr uint64_t kSetTweakableFloatElfVa = 0x144C63CULL;
constexpr int kTweakableManualShiftId = 0x268;       // 616 (enum: 0=AUTO, 1=MANUAL_REVERSE, 2=MANUAL)
constexpr int kTweakableManualReverseKphId = 0x269;  // 617
constexpr int kGearSelectionAuto = 0;
constexpr int kGearSelectionManualReverse = 1;
constexpr int kGearSelectionManual = 2;

// Verified mtParticleSystem live hot-reload VAs (libRealRacing3.so AArch64):
constexpr uint64_t kParticleSysGotElfVa = 0x1F6F1B8ULL;
constexpr uint64_t kParticleLoadFromFileElfVa = 0x11BA930ULL;

// Verified PlayerProfile offsets:
constexpr uintptr_t kProfileMapRootOff = 0x210ULL;
constexpr uintptr_t kProfileAcctRsOff = 0x220ULL;
constexpr uintptr_t kProfileAcctGoldOff = 0x340ULL;
constexpr uintptr_t kProfileAcctMsOff = 0x460ULL;

constexpr int32_t kCurrencyKeyGold = 1;
constexpr int32_t kCurrencyKeyRs = 2;
constexpr int32_t kCurrencyKeyMs = 3;

// AArch64 AAPCS64 indirect return buffer (40 bytes > 16 bytes => passed in x8).
struct CurrencyAddResult {
    int64_t words[5];
};
static_assert(sizeof(CurrencyAddResult) == 40,
              "CurrencyAccount::Add expects a 40-byte indirect return buffer in x8");

using GetPlayerProfileFn = void* (*)();
using CurrencyGetBalanceFn = int64_t (*)(const void* acctPlus8);
using CurrencyAccountAddFn = CurrencyAddResult (*)(void* acct, int64_t delta,
                                                   int source, int reason);
using CurrencyAccountSubFn = void (*)(void* acct, int64_t amount,
                                      int spendMode);
using CurrencyAccountResetDailyFn = void (*)(void* acct, int zero);
using SaveGameMgrMarkDirtyFn = void (*)(void* saveMgr);
using SaveGameMgrUpdateFn = void (*)(void* saveMgr, int flag);
using DriverLevelGetFameFn = uint64_t (*)(void* driverLevel);
using DriverLevelAddFameFn = void (*)(void* driverLevel, int32_t delta);
using SetTweakableIntFn = void (*)(int id, int val);
using SetTweakableFloatFn = void (*)(int id, float val);

// Android NDK libc++ 64-bit std::string long representation (bit 0 of cap = 1).
struct GuestLibcxxLongString {
    uint64_t cap;
    uint64_t len;
    const char* ptr;
};
static_assert(sizeof(GuestLibcxxLongString) == 24,
              "Guest libc++ std::string must be 24 bytes on AArch64");
using ParticleLoadFromFileFn = bool (*)(void* ps,
                                        const GuestLibcxxLongString* path);

bool isReadableRange(uintptr_t addr, size_t size) {
    if (addr < 0x100000ULL || addr >= 0x0000800000000000ULL || size == 0) {
        return false;
    }
    if (addr + size < addr) {
        return false;
    }
    MemoryInfo info{};
    u32 pageInfo = 0;
    const Result rc = svcQueryMemory(&info, &pageInfo, static_cast<u64>(addr));
    if (R_FAILED(rc)) {
        return false;
    }
    const uint32_t type = info.type & MemState_Type;
    if (type == MemType_Unmapped || type == MemType_Reserved) {
        return false;
    }
    if ((info.perm & Perm_R) == 0) {
        return false;
    }
    return static_cast<uint64_t>(addr) >= info.addr &&
           static_cast<uint64_t>(addr) + size <= info.addr + info.size;
}

bool isWritableRange(uintptr_t addr, size_t size) {
    if (addr < 0x100000ULL || addr >= 0x0000800000000000ULL || size == 0) {
        return false;
    }
    if (addr + size < addr) {
        return false;
    }
    MemoryInfo info{};
    u32 pageInfo = 0;
    const Result rc = svcQueryMemory(&info, &pageInfo, static_cast<u64>(addr));
    if (R_FAILED(rc)) {
        return false;
    }
    const uint32_t type = info.type & MemState_Type;
    if (type == MemType_Unmapped || type == MemType_Reserved) {
        return false;
    }
    if ((info.perm & Perm_Rw) != Perm_Rw) {
        return false;
    }
    return static_cast<uint64_t>(addr) >= info.addr &&
           static_cast<uint64_t>(addr) + size <= info.addr + info.size;
}

uintptr_t lookupCurrencyAccountInMap(uintptr_t profile, int32_t targetKey) {
    if (!isReadableRange(profile + kProfileMapRootOff, sizeof(uintptr_t))) {
        return 0;
    }
    uintptr_t node =
        *reinterpret_cast<const uintptr_t*>(profile + kProfileMapRootOff);
    for (int depth = 0; depth < 32 && node != 0; ++depth) {
        if (!isReadableRange(node, 48)) {
            return 0;
        }
        const int32_t key = *reinterpret_cast<const int32_t*>(node + 32);
        if (targetKey == key) {
            return *reinterpret_cast<const uintptr_t*>(node + 40);
        }
        node = (targetKey < key)
                   ? *reinterpret_cast<const uintptr_t*>(node + 0)
                   : *reinterpret_cast<const uintptr_t*>(node + 8);
    }
    return 0;
}

bool resolveCurrencyAccounts(uintptr_t* outBias, uintptr_t* outProfile,
                             uintptr_t* outRs, uintptr_t* outGold,
                             uintptr_t* outMs) {
    if (!loaderMainImageMapped()) {
        return false;
    }
    const uintptr_t bias = resolveMainImageLoadBias();
    if (bias == 0) {
        return false;
    }
    auto getProfile = reinterpret_cast<GetPlayerProfileFn>(
        bias + kGetPlayerProfileElfVa);
    void* rawProfile = getProfile();
    const uintptr_t profile = reinterpret_cast<uintptr_t>(rawProfile);
    if (!isReadableRange(profile, 0x580)) {
        return false;
    }

    const uintptr_t mapRs = lookupCurrencyAccountInMap(profile, kCurrencyKeyRs);
    const uintptr_t mapGold =
        lookupCurrencyAccountInMap(profile, kCurrencyKeyGold);
    const uintptr_t mapMs = lookupCurrencyAccountInMap(profile, kCurrencyKeyMs);
    if (!isWritableRange(mapRs, 0x120) || !isWritableRange(mapGold, 0x120) ||
        !isWritableRange(mapMs, 0x120)) {
        return false;
    }

    static bool s_loggedVerify = false;
    if (!s_loggedVerify) {
        s_loggedVerify = true;
        const bool offsetsMatch = (mapRs == profile + kProfileAcctRsOff) &&
                                  (mapGold == profile + kProfileAcctGoldOff) &&
                                  (mapMs == profile + kProfileAcctMsOff);
        char diag[256];
        std::snprintf(diag, sizeof(diag),
                      "profile=0x%llx rs=0x%llx gold=0x%llx ms=0x%llx "
                      "offsets_match=%d",
                      static_cast<unsigned long long>(profile),
                      static_cast<unsigned long long>(mapRs),
                      static_cast<unsigned long long>(mapGold),
                      static_cast<unsigned long long>(mapMs),
                      offsetsMatch ? 1 : 0);
        appendGuestBootLine(kMoneyLogPath, "money-profile-resolved", 0, 0,
                            diag);
    }

    *outBias = bias;
    *outProfile = profile;
    *outRs = mapRs;
    *outGold = mapGold;
    *outMs = mapMs;
    return true;
}

bool commitProfileSaveNow(uintptr_t bias) {
    const uintptr_t gotSlot = bias + kSaveGameMgrGotElfVa;
    if (!isReadableRange(gotSlot, sizeof(uintptr_t))) {
        return false;
    }
    const uintptr_t ppSaveMgr = *reinterpret_cast<const uintptr_t*>(gotSlot);
    if (!isReadableRange(ppSaveMgr, sizeof(uintptr_t))) {
        return false;
    }
    const uintptr_t saveMgr = *reinterpret_cast<const uintptr_t*>(ppSaveMgr);
    if (!isWritableRange(saveMgr, 0x180)) {
        return false;
    }
    auto markDirty = reinterpret_cast<SaveGameMgrMarkDirtyFn>(
        bias + kSaveGameMgrMarkDirtyElfVa);
    auto updateSave = reinterpret_cast<SaveGameMgrUpdateFn>(
        bias + kSaveGameMgrUpdateElfVa);
    markDirty(reinterpret_cast<void*>(saveMgr));
    updateSave(reinterpret_cast<void*>(saveMgr), 0);
    return true;
}

bool markProfileDirtyOnly(uintptr_t bias) {
    const uintptr_t gotSlot = bias + kSaveGameMgrGotElfVa;
    if (!isReadableRange(gotSlot, sizeof(uintptr_t))) {
        return false;
    }
    const uintptr_t ppSaveMgr = *reinterpret_cast<const uintptr_t*>(gotSlot);
    if (!isReadableRange(ppSaveMgr, sizeof(uintptr_t))) {
        return false;
    }
    const uintptr_t saveMgr = *reinterpret_cast<const uintptr_t*>(ppSaveMgr);
    if (!isWritableRange(saveMgr, 0x180)) {
        return false;
    }
    auto markDirty = reinterpret_cast<SaveGameMgrMarkDirtyFn>(
        bias + kSaveGameMgrMarkDirtyElfVa);
    markDirty(reinterpret_cast<void*>(saveMgr));
    return true;
}

bool syncGuestManualTransmission(bool enabled, unsigned long long frame) {
    static int s_appliedState = -1;
    const int desired = enabled ? kGearSelectionManual : kGearSelectionAuto;
    if (s_appliedState == desired) {
        return true;
    }
    if (!loaderMainImageMapped()) {
        return false;
    }
    const uintptr_t bias = resolveMainImageLoadBias();
    if (bias == 0) {
        return false;
    }
    const uintptr_t gotSlot = bias + kTweakablesGotElfVa;
    if (!isReadableRange(gotSlot, sizeof(uintptr_t))) {
        return false;
    }
    const uintptr_t ppTweak = *reinterpret_cast<const uintptr_t*>(gotSlot);
    if (!isReadableRange(ppTweak, sizeof(uintptr_t))) {
        return false;
    }
    const uintptr_t tweakMgr = *reinterpret_cast<const uintptr_t*>(ppTweak);
    if (!isWritableRange(tweakMgr, 0x12200)) {
        return false;
    }
    auto setInt =
        reinterpret_cast<SetTweakableIntFn>(bias + kSetTweakableIntElfVa);
    auto setFloat =
        reinterpret_cast<SetTweakableFloatFn>(bias + kSetTweakableFloatElfVa);
    setInt(kTweakableManualShiftId, desired);
    if (enabled) {
        setFloat(kTweakableManualReverseKphId, 20.0f);
    }
    s_appliedState = desired;
    char diag[128];
    std::snprintf(diag, sizeof(diag),
                  "manual_shift=%d tweak_mgr=0x%llx reverse_kph=20",
                  desired, static_cast<unsigned long long>(tweakMgr));
    appendGuestBootLine(kMoneyLogPath, "manual-transmission-sync", frame,
                        static_cast<unsigned long long>(desired), diag);
    return true;
}

[[gnu::noinline]] bool reloadGuestParticlesLive(platform::SmokeLevel level,
                                                unsigned long long frame) {
    if (!loaderMainImageMapped()) {
        return false;
    }
    const uintptr_t bias = resolveMainImageLoadBias();
    if (bias == 0) {
        return false;
    }
    const uintptr_t gotSlot = bias + kParticleSysGotElfVa;
    if (!isReadableRange(gotSlot, sizeof(uintptr_t))) {
        return false;
    }
    const uintptr_t ppPs = *reinterpret_cast<const uintptr_t*>(gotSlot);
    if (!isReadableRange(ppPs, sizeof(uintptr_t))) {
        return false;
    }
    const uintptr_t ps = *reinterpret_cast<const uintptr_t*>(ppPs);
    if (!isWritableRange(ps, 0x501C0)) {
        return false;
    }
    static constexpr char kParticlesPath[] = "particles/particles.bin";
    const GuestLibcxxLongString pathStr{
        0x21ULL,  // odd capacity => libc++ long-string flag (bit 0 = 1)
        sizeof(kParticlesPath) - 1u,
        kParticlesPath,
    };
    auto loadFn = reinterpret_cast<ParticleLoadFromFileFn>(
        bias + kParticleLoadFromFileElfVa);
    const bool ok = loadFn(reinterpret_cast<void*>(ps), &pathStr);
    char diag[128];
    std::snprintf(diag, sizeof(diag), "level=%s ok=%d ps=0x%llx",
                  platform::smokeLevelName(level), ok ? 1 : 0,
                  static_cast<unsigned long long>(ps));
    appendGuestBootLine(kMoneyLogPath, "particles-live-reload", frame,
                        ok ? 1ULL : 0ULL, diag);
    return ok;
}

// ---------------------------------------------------------------------------
// Live Reward Multiplier state (single-threaded on guest render thread)
// ---------------------------------------------------------------------------
struct RewardTracker {
    bool baselineReady{false};
    int stableSamples{0};
    int64_t lastRs{0};
    int64_t lastGold{0};
    int64_t lastMs{0};
    int64_t lastFame{0};
    unsigned long long lastPollFrame{0};
};
RewardTracker g_reward{};

void syncRewardBaselineFromCurrent(uintptr_t bias, uintptr_t profile,
                                   uintptr_t rsAcct, uintptr_t goldAcct,
                                   uintptr_t msAcct) {
    auto getBal = reinterpret_cast<CurrencyGetBalanceFn>(
        bias + kCurrencyGetBalanceElfVa);
    auto getFame = reinterpret_cast<DriverLevelGetFameFn>(
        bias + kDriverLevelGetFameElfVa);
    g_reward.lastRs = getBal(reinterpret_cast<const uint8_t*>(rsAcct) + 8);
    g_reward.lastGold = getBal(reinterpret_cast<const uint8_t*>(goldAcct) + 8);
    g_reward.lastMs = getBal(reinterpret_cast<const uint8_t*>(msAcct) + 8);
    const uintptr_t driverLevel = profile + kProfileDriverLevelOff;
    if (isReadableRange(driverLevel, 0x60)) {
        g_reward.lastFame =
            static_cast<int64_t>(getFame(reinterpret_cast<void*>(driverLevel)));
    }
    g_reward.baselineReady = true;
    g_reward.stableSamples = 2;
}

// ---------------------------------------------------------------------------
// Crisp 8x8 ASCII bitmap fallback font (32..126), LSB on the left.
// ---------------------------------------------------------------------------
static const uint8_t kFont8x8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' ' (32)
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // '!'
    {0x36,0x36,0x24,0x00,0x00,0x00,0x00,0x00}, // '"'
    {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, // '#'
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, // '$'
    {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, // '%'
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, // '&'
    {0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, // '''
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, // '('
    {0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, // ')'
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*'
    {0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00}, // '+'
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06}, // ','
    {0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00}, // '-'
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, // '.'
    {0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, // '/'
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, // '0'
    {0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, // '1'
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, // '2'
    {0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, // '3'
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, // '4'
    {0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, // '5'
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, // '6'
    {0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, // '7'
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, // '8'
    {0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, // '9'
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}, // ':'
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06}, // ';'
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, // '<'
    {0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00}, // '='
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, // '>'
    {0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, // '?'
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, // '@'
    {0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, // 'A'
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, // 'B'
    {0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, // 'C'
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, // 'D'
    {0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, // 'E'
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, // 'F'
    {0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, // 'G'
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, // 'H'
    {0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'I'
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, // 'J'
    {0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, // 'K'
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, // 'L'
    {0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, // 'M'
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, // 'N'
    {0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, // 'O'
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, // 'P'
    {0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, // 'Q'
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, // 'R'
    {0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, // 'S'
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'T'
    {0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, // 'U'
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'V'
    {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, // 'W'
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, // 'X'
    {0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, // 'Y'
    {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, // 'Z'
    {0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, // '['
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, // '\'
    {0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, // ']'
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, // '^'
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, // '_'
    {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00}, // '`'
    {0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00}, // 'a'
    {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00}, // 'b'
    {0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00}, // 'c'
    {0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00}, // 'd'
    {0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00}, // 'e'
    {0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00}, // 'f'
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F}, // 'g'
    {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00}, // 'h'
    {0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00}, // 'i'
    {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E}, // 'j'
    {0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00}, // 'k'
    {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'l'
    {0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00}, // 'm'
    {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00}, // 'n'
    {0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00}, // 'o'
    {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F}, // 'p'
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78}, // 'q'
    {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00}, // 'r'
    {0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00}, // 's'
    {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00}, // 't'
    {0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00}, // 'u'
    {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'v'
    {0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00}, // 'w'
    {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00}, // 'x'
    {0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F}, // 'y'
    {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00}, // 'z'
    {0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00}, // '{'
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, // '|'
    {0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00}, // '}'
    {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00}, // '~'
};

constexpr int kPanelW = 780;
constexpr int kPanelH = 560;
constexpr int kPickerW = 1160;
constexpr int kPickerH = 660;
constexpr int kPickerCols = 4;
constexpr int kPickerRows = 3;
constexpr int kPickerPerPage = kPickerCols * kPickerRows;
constexpr int kPickerThumbW = 256;
constexpr int kPickerThumbH = 116;
constexpr int kPickerCatCount = 6;
constexpr int kToastW = 580;
constexpr int kToastH = 56;

enum class PickerMode : int {
    None = 0,
    Cars = 1,
    Tracks = 2,
};

constexpr int kTabCount = 6;
constexpr int kCurrencyRowCount = 9;
constexpr int kSwitchRowCount = 15;
constexpr int kControlsRowCount = 25;
constexpr int kControlsVisibleRows = 15;
constexpr int kControlsKeyRowFirst = 17;
constexpr int kControlsKeyRowLast = 23;
constexpr int kControlsPresetRow = 24;
constexpr int kNextRowCount = 17;
constexpr int kTimeTrialRowCount = 16;
constexpr int kSaveSlotRowCount = kGuestSaveSlotCount;

// GBA-style save slot visual order:
//   Row 0: Slot 1 (Preset A — Full Unlock Save)
//   Row 1: Slot 2 (Preset B — Fresh Start Save)
//   Row 2: Slot 0 (Save 1 — User Default / Preserves existing progress!)
//   Row 3: Slot 3 (Save 2 — Blank user slot)
//   Row 4: Slot 4 (Save 3 — Blank user slot)
//   Row 5: Slot 5 (Save 4 — Blank user slot)
//   Row 6: Slot 6 (Save 5 — Blank user slot)
constexpr int kGbaSlotOrder[kSaveSlotRowCount] = {1, 2, 0, 3, 4, 5, 6};

inline int gbaSlotRowForId(int slot) {
    for (int i = 0; i < kSaveSlotRowCount; ++i) {
        if (kGbaSlotOrder[i] == slot) return i;
    }
    return 2;
}

inline bool gbaSlotIsPreset(int slot) {
    return (slot == 1 || slot == 2);
}

constexpr int64_t kRsSteps[5] = {1000LL, 10000LL, 100000LL, 1000000LL, 10000000LL};
constexpr int64_t kGoldSteps[5] = {10LL, 100LL, 1000LL, 10000LL, 100000LL};
constexpr int64_t kMsSteps[5] = {10000LL, 100000LL, 500000LL, 1000000LL, 5000000LL};
constexpr const char* kRsStepLabels[5] = {"1K", "10K", "100K", "1M", "10M"};
constexpr const char* kGoldStepLabels[5] = {"10", "100", "1K", "10K", "100K"};
constexpr const char* kMsStepLabels[5] = {"10K", "100K", "500K", "1M", "5M"};

struct OverlayState {
    bool open{false};
    bool dirty{true};
    bool comboWasHeld{false};
    bool configChecked{false};
    bool autoOpenArmed{false};
    unsigned long long autoOpenFrame{0};
    int autoOpenTab{0};
    int autoOpenPicker{0};
    int autoOpenPickerCat{0};
    int autoOpenPickerPage{0};

    int activeTab{0};    // 0=Currency, 1=Switch, 2=Controls, 3=Next Visuals, 4=Time Trial & Mods, 5=GBA Save Slots
    PickerMode pickerMode{PickerMode::None};
    int pickerCat{0};
    int pickerCursor{0};
    char pickerSearch[64]{};
    int selectedRow{0};  // Tab 0 (0..8)
    int switchRow{0};    // Tab 1 (0..14)
    int controlsRow{0};  // Tab 2 (0..19)
    int controlsScroll{0}; // Tab 2 visible window start (0..5)
    int nextRow{0};      // Tab 3 (0..16)
    int ttRow{0};        // Tab 4 (0..15)
    int saveSlotRow{2};  // Tab 5 (0..6, default Row 2 = Slot 0 User Save 1)
    int stepIndex{3};    // default: 1M R$, 10K Gold, 1M M$
    bool resetSaveArmed{false};
    int targetSaveSlot{0};
    bool slotSwitchArmed{false};
    bool slotSaveArmed{false};
    bool slotResetArmed{false};
    int testCopyToSlot{-1};
    int resetExitCountdown{0};

    // Interactive button capture state in Tab 2 (rows 5..11)
    int capturingKeyRow{-1};
    bool captureWaitRelease{false};

    int64_t liveRs{0};
    int64_t liveGold{0};
    int64_t liveMs{0};

    int64_t editRs{0};
    int64_t editGold{0};
    int64_t editMs{0};
    bool resetMsDaily{false};

    char statusMsg[160]{};
    bool statusIsError{false};
    int toastFramesRemaining{0};
    char toastMsg[160]{};

    uint64_t prevButtons{0};
    int repeatDirV{0};
    int repeatDirH{0};
    int repeatFramesV{0};
    int repeatFramesH{0};
    int settingsFlushCountdown{0};
};

OverlayState g_ui{};

// Cached Tab 5 save slot metadata (eliminates 7x SD directory walks per Up/Down tap!)
SaveSlotInfo g_saveSlotCache[kGuestSaveSlotCount]{};
bool g_saveSlotCacheValid = false;

inline void invalidateSaveSlotCache() {
    g_saveSlotCacheValid = false;
}

// FreeType CJK font state (render-thread only, zero std::mutex).
// Combines bundled NotoSansCJKsc-RR3Bootstrap.otf with Horizon OS shared fonts
// (Standard/JP, Traditional Chinese, Simplified Chinese, Ext Chinese) so
// Simplified Chinese, Traditional Chinese, English, and Japanese render with zero
// missing glyphs on both real Switch hardware and emulators.
FT_Library g_ftLib = nullptr;
FT_Face g_ftFace = nullptr;       // Primary bundled NotoSansCJKsc-RR3Bootstrap.otf
FT_Face g_ftFaceStd = nullptr;    // Horizon OS PlSharedFontType_Standard (JP/Latin)
FT_Face g_ftFaceTw = nullptr;     // Horizon OS PlSharedFontType_ChineseTraditional
FT_Face g_ftFaceSc = nullptr;     // Horizon OS PlSharedFontType_ChineseSimplified
FT_Face g_ftFaceScExt = nullptr;  // Horizon OS PlSharedFontType_ExtChineseSimplified
int g_ftFaceSize[5] = {0, 0, 0, 0, 0};
bool g_ftSharedOk[5] = {false, false, false, false, false};
bool g_ftPlOwned = false;
bool g_ftAttempted = false;
platform::OverlayLanguage g_renderLang = platform::OverlayLanguage::ZhHans;

inline const char* loc4(platform::OverlayLanguage lang,
                        const char* zhS, const char* zhT,
                        const char* en, const char* ja) {
    switch (lang) {
        case platform::OverlayLanguage::ZhHant: return zhT;
        case platform::OverlayLanguage::En: return en;
        case platform::OverlayLanguage::Ja: return ja;
        case platform::OverlayLanguage::ZhHans:
        default: return zhS;
    }
}

inline const char* gbaSlotBadge(int slot, platform::OverlayLanguage lang) {
    switch (slot) {
        case 1: return loc4(lang, "[预设A]", "[預設A]", "[PRE-A]", "[プリA]");
        case 2: return loc4(lang, "[预设B]", "[預設B]", "[PRE-B]", "[プリB]");
        case 0: return loc4(lang, "[存档1]", "[存檔1]", "[SAVE1]", "[枠 1]");
        case 3: return loc4(lang, "[存档2]", "[存檔2]", "[SAVE2]", "[枠 2]");
        case 4: return loc4(lang, "[存档3]", "[存檔3]", "[SAVE3]", "[枠 3]");
        case 5: return loc4(lang, "[存档4]", "[存檔4]", "[SAVE4]", "[枠 4]");
        case 6: return loc4(lang, "[存档5]", "[存檔5]", "[SAVE5]", "[枠 5]");
        default: return "[---]";
    }
}

inline const char* gbaSlotTitle(int slot, platform::OverlayLanguage lang) {
    switch (slot) {
        case 1:
            return loc4(lang, "全解锁满存档 (全车/全赛事/9900万)",
                        "全解鎖滿存檔 (全車/全賽事/9900萬)",
                        "FULL UNLOCK PRESET (ALL CARS / 99M)",
                        "全解放プリセット (全車・9900万)");
        case 2:
            return loc4(lang, "从零开始存档 (线性开荒初始档)",
                        "從零開始存檔 (線性開荒初始檔)",
                        "FRESH START PRESET (NEW CAREER)",
                        "最初からプリセット (新規キャリア)");
        case 0:
            return loc4(lang, "用户存档 1 (默认 · 保留原存档)",
                        "用戶存檔 1 (預設 · 保留原存檔)",
                        "USER SAVE 1 (DEFAULT / EXISTING)",
                        "ユーザーセーブ 1 (標準・既存)");
        case 3:
            return loc4(lang, "用户存档 2", "用戶存檔 2", "USER SAVE 2", "ユーザーセーブ 2");
        case 4:
            return loc4(lang, "用户存档 3", "用戶存檔 3", "USER SAVE 3", "ユーザーセーブ 3");
        case 5:
            return loc4(lang, "用户存档 4", "用戶存檔 4", "USER SAVE 4", "ユーザーセーブ 4");
        case 6:
            return loc4(lang, "用户存档 5", "用戶存檔 5", "USER SAVE 5", "ユーザーセーブ 5");
        default:
            return "SAVE SLOT";
    }
}

inline const char* gbaSlotShortName(int slot, platform::OverlayLanguage lang) {
    switch (slot) {
        case 1: return loc4(lang, "预设:全解锁满存档", "預設:全解鎖滿存檔", "PRESET: FULL UNLOCK", "プリA:全解放");
        case 2: return loc4(lang, "预设:从零开始", "預設:從零開始", "PRESET: FRESH START", "プリB:最初から");
        case 0: return loc4(lang, "用户存档 1", "用戶存檔 1", "USER SAVE 1", "セーブ 1");
        case 3: return loc4(lang, "用户存档 2", "用戶存檔 2", "USER SAVE 2", "セーブ 2");
        case 4: return loc4(lang, "用户存档 3", "用戶存檔 3", "USER SAVE 3", "セーブ 3");
        case 5: return loc4(lang, "用户存档 4", "用戶存檔 4", "USER SAVE 4", "セーブ 4");
        case 6: return loc4(lang, "用户存档 5", "用戶存檔 5", "USER SAVE 5", "セーブ 5");
        default: return "SAVE";
    }
}

inline void formatSaveBytesLabel(uint64_t bytes, char* out, size_t outSize) {
    if (bytes >= 1048576ULL) {
        std::snprintf(out, outSize, "%.2f MB",
                      static_cast<double>(bytes) / 1048576.0);
    } else if (bytes > 0) {
        std::snprintf(out, outSize, "%llu KB",
                      static_cast<unsigned long long>((bytes + 1023ULL) / 1024ULL));
    } else {
        std::snprintf(out, outSize, "0 KB");
    }
}

inline platform::OverlayLanguage currentOverlayLang(
    const platform::SwitchSettings& s) {
    // Respects both s.overlayLanguage and legacy s.overlayChinese toggle.
    return platform::effectiveOverlayLanguage(s);
}

// GL resources (double-buffered ping-pong textures + static 3-quad VBO to eliminate
// Mesa Nouveau nouveau_bo_wait() stalls and per-frame glBufferSubData!)
GLuint g_overlayProg = 0;
GLint g_overlayUTexLoc = -1;
GLuint g_overlayTex[2] = {0, 0};
GLuint g_overlayVbo = 0;
int g_overlayTexW[2] = {0, 0};
int g_overlayTexH[2] = {0, 0};
int g_overlayTexIdx = 0;
bool g_glAttempted = false;
bool g_glReady = false;
std::vector<uint32_t> g_canvas;

// ---------------------------------------------------------------------------
// O(1) In-RAM FreeType Glyph Cache (render-thread only, zero mutexes).
// Eliminates repeated 16.4 MB OTF/CFF disk seeks & cubic Bezier rasterization
// on every D-pad tap (drops full panel redraw from ~200 ms to < 0.5 ms!).
// ---------------------------------------------------------------------------
struct CachedGlyph {
    uint64_t key{0};       // bit 63 set when occupied
    int16_t advanceX{0};
    int16_t bitmapLeft{0};
    int16_t bitmapTop{0};
    uint16_t width{0};
    uint16_t rows{0};
    uint32_t poolOffset{0};
};

constexpr size_t kGlyphCacheSize = 4096;
constexpr size_t kGlyphCacheMask = kGlyphCacheSize - 1;
constexpr size_t kGlyphPoolLimit = 2u * 1024u * 1024u;  // 2 MiB max alpha pool
std::vector<CachedGlyph> g_glyphTable;
size_t g_glyphTableUsed = 0;
std::vector<uint8_t> g_glyphPool;
int g_cachedAscender[4][48]{};

void clearOverlayGlyphCache() {
    g_glyphTable.clear();
    g_glyphTable.shrink_to_fit();
    g_glyphTableUsed = 0;
    g_glyphPool.clear();
    g_glyphPool.shrink_to_fit();
    std::memset(g_cachedAscender, 0, sizeof(g_cachedAscender));
}

bool verifyOverlaySharedFontFace(FT_Face face, uint32_t probeCp,
                                   bool requireCenterInk) {
    if (face == nullptr || face->num_glyphs < 3000) {
        return false;
    }
    const FT_UInt gi = FT_Get_Char_Index(face, probeCp);
    if (gi == 0) {
        return false;
    }
    if (FT_Set_Pixel_Sizes(face, 0, 20) != 0) {
        return false;
    }
    if (FT_Load_Glyph(face, gi, FT_LOAD_RENDER) != 0) {
        return false;
    }
    const FT_Bitmap& bm = face->glyph->bitmap;
    if (bm.buffer == nullptr || bm.width < 6 || bm.rows < 6) {
        return false;
    }
    const int pitch = bm.pitch >= 0 ? bm.pitch : -bm.pitch;
    unsigned nonZero = 0;
    for (unsigned r = 0; r < bm.rows; ++r) {
        const uint8_t* row = bm.buffer + r * pitch;
        for (unsigned c = 0; c < bm.width; ++c) {
            if (row[c] > 32) ++nonZero;
        }
    }
    if (nonZero < 12) {
        return false;
    }
    if (requireCenterInk) {
        const uint8_t center =
            bm.buffer[(bm.rows / 2) * pitch + (bm.width / 2)];
        if (center < 48) {
            return false;
        }
    }
    return true;
}

bool ensureOverlayFont() {
    if (g_ftFace != nullptr || g_ftFaceStd != nullptr ||
        g_ftFaceTw != nullptr || g_ftFaceSc != nullptr) {
        return true;
    }
    if (g_ftAttempted) {
        return false;
    }
    g_ftAttempted = true;
    if (FT_Init_FreeType(&g_ftLib) != 0) {
        g_ftLib = nullptr;
        return false;
    }
    char fontPath[512]{};
    // Prefer SD-card hotfix full 44,810-glyph Noto CJK font (so v0.43.0-v0.43.4 Hotfix ZIP
    // upgraders also receive complete zh_tw/ja coverage without redownloading Base.nsp).
    static constexpr const char* kSdFullFont =
        "sdmc:/switch/rr3-native-rehost/ui/NotoSansCJKsc-RR3Bootstrap.otf";
    if (FT_New_Face(g_ftLib, kSdFullFont, 0, &g_ftFace) != 0) {
        g_ftFace = nullptr;
        const char* resolved =
            resolvePortAssetPath("romfs:/ui/NotoSansCJKsc-RR3Bootstrap.otf",
                                 fontPath, sizeof(fontPath))
                ? fontPath
                : "romfs:/ui/NotoSansCJKsc-RR3Bootstrap.otf";
        if (FT_New_Face(g_ftLib, resolved, 0, &g_ftFace) != 0) {
            g_ftFace = nullptr;
        }
    }

    // Probe Nintendo Switch OS shared fonts (pl:u) for complete Traditional
    // Chinese (zh_tw), Japanese (ja), and extended Simplified Chinese coverage.
    if (R_SUCCEEDED(plInitialize(PlServiceType_User))) {
        g_ftPlOwned = true;
        auto loadShared = [&](PlSharedFontType type, FT_Face* outFace) {
            PlFontData fontData{};
            if (R_SUCCEEDED(plGetSharedFontByType(&fontData, type)) &&
                fontData.address != nullptr && fontData.size > 0) {
                FT_Face face = nullptr;
                if (FT_New_Memory_Face(
                        g_ftLib,
                        static_cast<const FT_Byte*>(fontData.address),
                        static_cast<FT_Long>(fontData.size), 0, &face) == 0 &&
                    face != nullptr) {
                    *outFace = face;
                }
            }
        };
        loadShared(PlSharedFontType_Standard, &g_ftFaceStd);
        loadShared(PlSharedFontType_ChineseTraditional, &g_ftFaceTw);
        loadShared(PlSharedFontType_ChineseSimplified, &g_ftFaceSc);
        loadShared(PlSharedFontType_ExtChineseSimplified, &g_ftFaceScExt);
    }

    g_ftSharedOk[0] = (g_ftFace != nullptr);
    g_ftSharedOk[1] = verifyOverlaySharedFontFace(g_ftFaceStd, 0x0041u, false);
    g_ftSharedOk[2] = verifyOverlaySharedFontFace(g_ftFaceTw, 0x4E2Du, true);
    g_ftSharedOk[3] = verifyOverlaySharedFontFace(g_ftFaceSc, 0x4E2Du, true);
    g_ftSharedOk[4] = verifyOverlaySharedFontFace(g_ftFaceScExt, 0x3400u, false);

    for (int i = 0; i < 5; ++i) {
        g_ftFaceSize[i] = 0;
    }
    {
        char diag[160];
        std::snprintf(diag, sizeof(diag),
                      "otf=%d ram_std=%d ram_tw=%d ram_sc=%d ram_scext=%d",
                      g_ftSharedOk[0] ? 1 : 0, g_ftSharedOk[1] ? 1 : 0,
                      g_ftSharedOk[2] ? 1 : 0, g_ftSharedOk[3] ? 1 : 0,
                      g_ftSharedOk[4] ? 1 : 0);
        appendGuestBootLine(kMoneyLogPath, "overlay-font-init", 0, 0, diag);
    }

    if (g_ftFace == nullptr && g_ftFaceStd == nullptr &&
        g_ftFaceTw == nullptr && g_ftFaceSc == nullptr &&
        g_ftFaceScExt == nullptr) {
        if (g_ftPlOwned) {
            plExit();
            g_ftPlOwned = false;
        }
        FT_Done_FreeType(g_ftLib);
        g_ftLib = nullptr;
        return false;
    }
    return true;
}

void releaseOverlayFont() {
    auto doneFace = [](FT_Face& f) {
        if (f != nullptr) {
            FT_Done_Face(f);
            f = nullptr;
        }
    };
    doneFace(g_ftFace);
    doneFace(g_ftFaceStd);
    doneFace(g_ftFaceTw);
    doneFace(g_ftFaceSc);
    doneFace(g_ftFaceScExt);
    for (int i = 0; i < 5; ++i) {
        g_ftFaceSize[i] = 0;
        g_ftSharedOk[i] = false;
    }
    if (g_ftLib != nullptr) {
        FT_Done_FreeType(g_ftLib);
        g_ftLib = nullptr;
    }
    if (g_ftPlOwned) {
        plExit();
        g_ftPlOwned = false;
    }
    g_ftAttempted = false;
    clearOverlayGlyphCache();
}

FT_Face overlayFaceBySlot(int slot) {
    switch (slot) {
        case 0: return g_ftFace;
        case 1: return g_ftFaceStd;
        case 2: return g_ftFaceTw;
        case 3: return g_ftFaceSc;
        case 4: return g_ftFaceScExt;
        default: return nullptr;
    }
}

FT_Face ensureFacePixelSize(int slot, int pixelSize) {
    FT_Face face = overlayFaceBySlot(slot);
    if (face == nullptr) return nullptr;
    if (g_ftFaceSize[slot] != pixelSize) {
        FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(pixelSize));
        g_ftFaceSize[slot] = pixelSize;
    }
    return face;
}

FT_Face pickOverlayFaceForCodepoint(uint32_t cp, int pixelSize,
                                    FT_UInt* outGlyphIdx) {
    // Slot map: 0=FullNotoCJK(44,810 glyphs, file-backed OTF), 1=Standard(RAM TTF),
    // 2=CN_Trad(RAM TTF), 3=CN_Simp(RAM TTF), 4=CN_SimpExt(RAM TTF).
    // Prioritize verified in-RAM Horizon OS shared TTF fonts first (~15x faster cold
    // tab opens on real Switch: ~20 ms instead of 230-367 ms), while emulator stub
    // fonts fail verifyOverlaySharedFontFace() and seamlessly fall through to slot 0!
    int order[5] = {3, 4, 1, 0, 2};
    if (cp < 0x80u) {
        order[0] = 1; order[1] = 3; order[2] = 0; order[3] = 2; order[4] = 4;
    } else if (g_renderLang == platform::OverlayLanguage::ZhHant) {
        order[0] = 2; order[1] = 1; order[2] = 0; order[3] = 3; order[4] = 4;
    } else if (g_renderLang == platform::OverlayLanguage::Ja) {
        order[0] = 1; order[1] = 2; order[2] = 0; order[3] = 3; order[4] = 4;
    } else if (g_renderLang == platform::OverlayLanguage::En) {
        order[0] = 1; order[1] = 3; order[2] = 0; order[3] = 2; order[4] = 4;
    } else {
        order[0] = 3; order[1] = 4; order[2] = 1; order[3] = 0; order[4] = 2;
    }

    FT_Face fallback = nullptr;
    int fallbackSlot = -1;
    for (int i = 0; i < 5; ++i) {
        const int slot = order[i];
        if (slot != 0 && !g_ftSharedOk[slot]) continue;
        FT_Face face = overlayFaceBySlot(slot);
        if (face == nullptr) continue;
        if (fallback == nullptr) {
            fallback = face;
            fallbackSlot = slot;
        }
        const FT_UInt gi = FT_Get_Char_Index(face, cp);
        if (gi != 0) {
            ensureFacePixelSize(slot, pixelSize);
            if (outGlyphIdx != nullptr) *outGlyphIdx = gi;
            return face;
        }
    }
    if (fallback != nullptr) {
        ensureFacePixelSize(fallbackSlot, pixelSize);
        if (outGlyphIdx != nullptr) *outGlyphIdx = 0;
    }
    return fallback;
}

inline uint32_t rgbaPack(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

inline uint32_t blendPixel(uint32_t dst, uint32_t src, uint8_t coverage) {
    const uint32_t srcA = ((((src >> 24) & 0xFFu) * coverage) + 128u) >> 8;
    if (srcA == 0u) return dst;
    if (srcA >= 255u) return (src & 0x00FFFFFFu) | 0xFF000000u;
    const uint32_t inv = 255u - srcA;
    const uint32_t r = (((src & 0xFFu) * srcA + (dst & 0xFFu) * inv) + 128u) >> 8;
    const uint32_t g =
        ((((src >> 8) & 0xFFu) * srcA + ((dst >> 8) & 0xFFu) * inv) + 128u) >> 8;
    const uint32_t b =
        ((((src >> 16) & 0xFFu) * srcA + ((dst >> 16) & 0xFFu) * inv) + 128u) >> 8;
    const uint32_t dstA = (dst >> 24) & 0xFFu;
    const uint32_t outA = srcA + ((dstA * inv + 128u) >> 8);
    return rgbaPack(static_cast<uint8_t>(r > 255u ? 255u : r),
                    static_cast<uint8_t>(g > 255u ? 255u : g),
                    static_cast<uint8_t>(b > 255u ? 255u : b),
                    static_cast<uint8_t>(outA > 255u ? 255u : outA));
}

void fillRect(uint32_t* buf, int cw, int ch, int x, int y, int w, int h,
              uint32_t color) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > cw ? cw : x + w;
    int y1 = y + h > ch ? ch : y + h;
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = buf + py * cw;
        for (int px = x0; px < x1; ++px) {
            row[px] = color;
        }
    }
}

void drawBorder(uint32_t* buf, int cw, int ch, int x, int y, int w, int h,
                int thickness, uint32_t color) {
    fillRect(buf, cw, ch, x, y, w, thickness, color);
    fillRect(buf, cw, ch, x, y + h - thickness, w, thickness, color);
    fillRect(buf, cw, ch, x, y, thickness, h, color);
    fillRect(buf, cw, ch, x + w - thickness, y, thickness, h, color);
}

void drawCharScaled(uint32_t* buf, int cw, int ch, int x, int y, char c,
                    int scale, uint32_t color, uint32_t shadow) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (uc < 32 || uc > 126) return;
    const uint8_t* glyph = kFont8x8[uc - 32];
    for (int gy = 0; gy < 8; ++gy) {
        const uint8_t bits = glyph[gy];
        if (bits == 0) continue;
        for (int gx = 0; gx < 8; ++gx) {
            if ((bits & (1u << gx)) == 0) continue;
            if (shadow != 0) {
                fillRect(buf, cw, ch, x + gx * scale + 1, y + gy * scale + 1,
                         scale, scale, shadow);
            }
            fillRect(buf, cw, ch, x + gx * scale, y + gy * scale, scale, scale,
                     color);
        }
    }
}

uint32_t nextUtf8Codepoint(const char*& p) {
    const unsigned char c0 = static_cast<unsigned char>(*p);
    if (c0 == 0) return 0;
    ++p;
    if (c0 < 0x80u) return c0;
    if ((c0 & 0xE0u) == 0xC0u) {
        const unsigned char c1 = static_cast<unsigned char>(*p);
        if ((c1 & 0xC0u) != 0x80u) return '?';
        ++p;
        return ((static_cast<uint32_t>(c0 & 0x1Fu) << 6) |
                static_cast<uint32_t>(c1 & 0x3Fu));
    }
    if ((c0 & 0xF0u) == 0xE0u) {
        const unsigned char c1 = static_cast<unsigned char>(p[0]);
        if ((c1 & 0xC0u) != 0x80u) return '?';
        const unsigned char c2 = static_cast<unsigned char>(p[1]);
        if ((c2 & 0xC0u) != 0x80u) {
            ++p;
            return '?';
        }
        p += 2;
        return ((static_cast<uint32_t>(c0 & 0x0Fu) << 12) |
                (static_cast<uint32_t>(c1 & 0x3Fu) << 6) |
                static_cast<uint32_t>(c2 & 0x3Fu));
    }
    if ((c0 & 0xF8u) == 0xF0u) {
        const unsigned char c1 = static_cast<unsigned char>(p[0]);
        const unsigned char c2 = static_cast<unsigned char>(p[1]);
        const unsigned char c3 = static_cast<unsigned char>(p[2]);
        if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u ||
            (c3 & 0xC0u) != 0x80u) {
            return '?';
        }
        p += 3;
        return ((static_cast<uint32_t>(c0 & 0x07u) << 18) |
                (static_cast<uint32_t>(c1 & 0x3Fu) << 12) |
                (static_cast<uint32_t>(c2 & 0x3Fu) << 6) |
                static_cast<uint32_t>(c3 & 0x3Fu));
    }
    return '?';
}

inline uint64_t hashGlyphKey(uint64_t k) {
    k = (k ^ (k >> 30)) * 0xBF58476D1CE4E5B9ULL;
    k = (k ^ (k >> 27)) * 0x94D049BB133111EBULL;
    return k ^ (k >> 31);
}

int cachedAscenderPx(int pixelSize) {
    const int langIdx = static_cast<int>(g_renderLang) & 3;
    if (pixelSize > 0 && pixelSize < 48 && g_cachedAscender[langIdx][pixelSize] > 0) {
        return g_cachedAscender[langIdx][pixelSize];
    }
    FT_Face refFace = ensureFacePixelSize(0, pixelSize);
    if (refFace == nullptr) refFace = ensureFacePixelSize(1, pixelSize);
    if (refFace == nullptr) refFace = ensureFacePixelSize(2, pixelSize);
    if (refFace == nullptr) refFace = ensureFacePixelSize(3, pixelSize);
    const int rawAsc =
        (refFace != nullptr)
            ? static_cast<int>(refFace->size->metrics.ascender >> 6)
            : (pixelSize * 4 / 5);
    const int asc = rawAsc > 0 ? rawAsc : (pixelSize * 4 / 5);
    if (pixelSize > 0 && pixelSize < 48) {
        g_cachedAscender[langIdx][pixelSize] = asc;
    }
    return asc;
}

const CachedGlyph* getCachedGlyph(uint32_t cp, int pixelSize) {
    if (g_glyphTable.empty()) {
        g_glyphTable.resize(kGlyphCacheSize);
        g_glyphPool.reserve(256u * 1024u);
        g_glyphTableUsed = 0;
    }
    const uint64_t key =
        (1ULL << 63) |
        (static_cast<uint64_t>(cp & 0x1FFFFFu) << 12) |
        (static_cast<uint64_t>(static_cast<int>(g_renderLang) & 0xFu) << 8) |
        static_cast<uint64_t>(pixelSize & 0xFF);
    size_t idx = static_cast<size_t>(hashGlyphKey(key)) & kGlyphCacheMask;
    for (size_t probe = 0; probe < 64; ++probe) {
        CachedGlyph& slot = g_glyphTable[idx];
        if (slot.key == key) {
            return &slot;
        }
        if (slot.key == 0ULL) {
            break;
        }
        idx = (idx + 1u) & kGlyphCacheMask;
    }

    // Reset cache cleanly if load factor > 75% or alpha pool exceeds 2 MiB.
    if (g_glyphTableUsed >= (kGlyphCacheSize * 3u) / 4u ||
        g_glyphPool.size() >= kGlyphPoolLimit ||
        g_glyphTable[idx].key != 0ULL) {
        std::fill(g_glyphTable.begin(), g_glyphTable.end(), CachedGlyph{});
        g_glyphTableUsed = 0;
        g_glyphPool.clear();
        idx = static_cast<size_t>(hashGlyphKey(key)) & kGlyphCacheMask;
    }

    FT_UInt gi = 0;
    FT_Face face = pickOverlayFaceForCodepoint(cp, pixelSize, &gi);
    if (face == nullptr || FT_Load_Glyph(face, gi, FT_LOAD_RENDER) != 0) {
        return nullptr;
    }
    const FT_GlyphSlot glyph = face->glyph;
    const unsigned rows = glyph->bitmap.rows;
    const unsigned cols = glyph->bitmap.width;
    const int pitch = glyph->bitmap.pitch;
    const uint32_t poolOff = static_cast<uint32_t>(g_glyphPool.size());
    if (rows > 0 && cols > 0 && glyph->bitmap.buffer != nullptr) {
        const size_t bytes = static_cast<size_t>(rows) * static_cast<size_t>(cols);
        g_glyphPool.resize(poolOff + bytes);
        uint8_t* dst = g_glyphPool.data() + poolOff;
        if (pitch == static_cast<int>(cols)) {
            std::memcpy(dst, glyph->bitmap.buffer, bytes);
        } else {
            for (unsigned r = 0; r < rows; ++r) {
                std::memcpy(dst + static_cast<size_t>(r) * cols,
                            glyph->bitmap.buffer + static_cast<size_t>(r) * pitch,
                            cols);
            }
        }
    }

    CachedGlyph& out = g_glyphTable[idx];
    out.key = key;
    out.advanceX = static_cast<int16_t>(glyph->advance.x >> 6);
    out.bitmapLeft = static_cast<int16_t>(glyph->bitmap_left);
    out.bitmapTop = static_cast<int16_t>(glyph->bitmap_top);
    out.width = static_cast<uint16_t>(cols);
    out.rows = static_cast<uint16_t>(rows);
    out.poolOffset = poolOff;
    ++g_glyphTableUsed;
    return &out;
}

int measureTextPx(const char* s, int pixelSize) {
    if (s == nullptr || s[0] == '\0') return 0;
    if (!ensureOverlayFont()) {
        const int scale = pixelSize >= 16 ? 2 : 1;
        return static_cast<int>(std::strlen(s)) * 8 * scale;
    }
    int width = 0;
    const char* cur = s;
    while (*cur != '\0') {
        const uint32_t cp = nextUtf8Codepoint(cur);
        if (cp == 0) break;
        const CachedGlyph* cg = getCachedGlyph(cp, pixelSize);
        if (cg != nullptr) {
            width += cg->advanceX;
        }
    }
    return width;
}

void drawTextPx(uint32_t* buf, int cw, int ch, int x, int topY, const char* s,
                int pixelSize, uint32_t color, uint32_t shadow = 0) {
    if (s == nullptr || s[0] == '\0') return;
    if (!ensureOverlayFont()) {
        const int scale = pixelSize >= 16 ? 2 : 1;
        const int adv = 8 * scale;
        for (int i = 0; s[i] != '\0'; ++i) {
            drawCharScaled(buf, cw, ch, x + i * adv, topY, s[i], scale, color,
                           shadow);
        }
        return;
    }
    const int baseline = topY + cachedAscenderPx(pixelSize);
    const char* cur = s;
    int penX = x;
    while (*cur != '\0') {
        const uint32_t cp = nextUtf8Codepoint(cur);
        if (cp == 0) break;
        const CachedGlyph* cg = getCachedGlyph(cp, pixelSize);
        if (cg == nullptr) continue;
        const int cols = cg->width;
        const int rows = cg->rows;
        if (rows > 0 && cols > 0) {
            const uint8_t* alphaBase = g_glyphPool.data() + cg->poolOffset;
            const int gx = penX + cg->bitmapLeft;
            const int gy = baseline - cg->bitmapTop;
            if (shadow != 0) {
                const int sr0 = std::max(0, -(gy + 1));
                const int sr1 = std::min(rows, ch - (gy + 1));
                const int sc0 = std::max(0, -(gx + 1));
                const int sc1 = std::min(cols, cw - (gx + 1));
                for (int r = sr0; r < sr1; ++r) {
                    const uint8_t* aRow = alphaBase + r * cols;
                    uint32_t* dstRow = buf + (gy + 1 + r) * cw + (gx + 1);
                    for (int c = sc0; c < sc1; ++c) {
                        const uint8_t a = aRow[c];
                        if (a != 0) {
                            dstRow[c] = blendPixel(dstRow[c], shadow, a);
                        }
                    }
                }
            }
            const int r0 = std::max(0, -gy);
            const int r1 = std::min(rows, ch - gy);
            const int c0 = std::max(0, -gx);
            const int c1 = std::min(cols, cw - gx);
            for (int r = r0; r < r1; ++r) {
                const uint8_t* aRow = alphaBase + r * cols;
                uint32_t* dstRow = buf + (gy + r) * cw + gx;
                for (int c = c0; c < c1; ++c) {
                    const uint8_t a = aRow[c];
                    if (a != 0) {
                        dstRow[c] = blendPixel(dstRow[c], color, a);
                    }
                }
            }
        }
        penX += cg->advanceX;
    }
}

void drawTextRightPx(uint32_t* buf, int cw, int ch, int rightX, int topY,
                     const char* s, int pixelSize, uint32_t color,
                     uint32_t shadow = 0) {
    if (s == nullptr || s[0] == '\0') return;
    const int w = measureTextPx(s, pixelSize);
    drawTextPx(buf, cw, ch, rightX - w, topY, s, pixelSize, color, shadow);
}

void drawTextCenterPx(uint32_t* buf, int cw, int ch, int centerX, int topY,
                      const char* s, int pixelSize, uint32_t color,
                      uint32_t shadow = 0) {
    if (s == nullptr || s[0] == '\0') return;
    const int w = measureTextPx(s, pixelSize);
    drawTextPx(buf, cw, ch, centerX - w / 2, topY, s, pixelSize, color, shadow);
}

void drawTextClippedPx(uint32_t* buf, int cw, int ch, int x, int topY,
                       const char* s, int pixelSize, int maxW, uint32_t color,
                       uint32_t shadow = 0) {
    if (s == nullptr || s[0] == '\0' || maxW <= 8) return;
    if (measureTextPx(s, pixelSize) <= maxW) {
        drawTextPx(buf, cw, ch, x, topY, s, pixelSize, color, shadow);
        return;
    }
    const int ellW = measureTextPx("..", pixelSize);
    const int budget = maxW > ellW ? (maxW - ellW) : maxW;
    char out[256]{};
    size_t outLen = 0;
    int accW = 0;
    const char* p = s;
    const bool hasFont = ensureOverlayFont();
    const int fallbackAdv = (pixelSize >= 16 ? 2 : 1) * 8;
    while (*p != '\0' && outLen + 8 < sizeof(out)) {
        const char* prev = p;
        const uint32_t cp = nextUtf8Codepoint(p);
        if (cp == 0) break;
        int gw = fallbackAdv;
        if (hasFont) {
            const CachedGlyph* cg = getCachedGlyph(cp, pixelSize);
            gw = (cg != nullptr) ? cg->advanceX : 0;
        }
        if (accW + gw > budget) break;
        accW += gw;
        const size_t bytes = static_cast<size_t>(p - prev);
        std::memcpy(out + outLen, prev, bytes);
        outLen += bytes;
    }
    if (outLen + 3 < sizeof(out)) {
        out[outLen++] = '.';
        out[outLen++] = '.';
    }
    out[outLen] = '\0';
    drawTextPx(buf, cw, ch, x, topY, out, pixelSize, color, shadow);
}

void fillRectBlend(uint32_t* buf, int cw, int ch, int x, int y, int w, int h,
                   uint32_t color) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > cw ? cw : x + w;
    int y1 = y + h > ch ? ch : y + h;
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = buf + py * cw;
        for (int px = x0; px < x1; ++px) {
            row[px] = blendPixel(row[px], color, 255);
        }
    }
}

// ---------------------------------------------------------------------------
// v0.88.0 Ultra-Fast Visual Car & Track Browser:
// Pre-baked BC1/DXT1 Thumbnail Pack (romfs:/ui/mod_thumbs.bin, 7.75 MiB for
// all 547 AC cars + tracks) + Persistent 48-Slot LRU Cache (all 12 cards per
// page load in ONE single ~1.5 ms frame, zero 1-by-1 libpng stall!).
// ---------------------------------------------------------------------------
constexpr size_t kThumbDxt1Bytes = (kPickerThumbW / 4) * (kPickerThumbH / 4) * 8;  // 14,848 B

struct ThumbPackIndexEntry {
    uint64_t hash64;
    uint32_t crc32;
    uint32_t dataOffset;
};
static_assert(sizeof(ThumbPackIndexEntry) == 16, "Packed 16-byte index entry");

struct ThumbPackReader {
    bool attempted{false};
    bool ready{false};
    std::FILE* fp{nullptr};
    std::vector<ThumbPackIndexEntry> index;
    uint8_t dxtBuf[kThumbDxt1Bytes]{};
};
ThumbPackReader g_thumbPack;

struct PickerThumbEntry {
    char key[128]{};
    uint64_t lastUsed{0};
    bool ok{false};
    std::vector<uint32_t> pixels;  // kPickerThumbW * kPickerThumbH
};

constexpr size_t kMaxPickerThumbCache = 64;  // 5+ pages kept warm across close/reopen (~7.25 MiB)
constexpr int kPickerPngFallbackBudgetPerFrame = 4;  // Only used for custom SD-card PNGs not in pack
std::vector<PickerThumbEntry> g_thumbCache;
uint64_t g_thumbUseClock = 0;
std::vector<int> g_pickerItems;
int g_pickerCatCounts[kPickerCatCount]{};
bool g_pickerCatCountsValid = false;
int g_pickerDecodeBudgetLeft = kPickerPngFallbackBudgetPerFrame;
bool g_pickerHasPendingThumbs = false;
int g_pickerFramePackHits = 0;
int g_pickerFrameCacheHits = 0;
int g_pickerFramePngLoads = 0;

uint64_t thumbKeyFnv1a64(const char* s, size_t len) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(s[i]);
        h *= 0x100000001B3ULL;
    }
    return h;
}

uint32_t thumbKeyCrc32(const char* s, size_t len) {
    static uint32_t s_table[256]{};
    static bool s_init = false;
    if (!s_init) {
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t c = i;
            for (int b = 0; b < 8; ++b) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            s_table[i] = c;
        }
        s_init = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc = s_table[(crc ^ static_cast<uint8_t>(s[i])) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

bool ensureThumbPackOpen() {
    if (g_thumbPack.ready) return true;
    if (g_thumbPack.attempted) return false;
    g_thumbPack.attempted = true;

    static constexpr const char* kSdPack =
        "sdmc:/switch/rr3-native-rehost/ui/mod_thumbs.bin";
    std::FILE* fp = std::fopen(kSdPack, "rb");
    if (fp == nullptr) {
        char packPath[512]{};
        const char* resolved =
            resolvePortAssetPath("romfs:/ui/mod_thumbs.bin", packPath, sizeof(packPath))
                ? packPath
                : "romfs:/ui/mod_thumbs.bin";
        fp = std::fopen(resolved, "rb");
    }
    if (fp == nullptr) {
        return false;
    }
    uint8_t hdr[16]{};
    if (std::fread(hdr, 1, 16, fp) != 16 ||
        std::memcmp(hdr, "RR3T", 4) != 0) {
        std::fclose(fp);
        return false;
    }
    uint32_t ver = 0, cnt = 0;
    uint16_t tw = 0, th = 0;
    std::memcpy(&ver, hdr + 4, 4);
    std::memcpy(&cnt, hdr + 8, 4);
    std::memcpy(&tw, hdr + 12, 2);
    std::memcpy(&th, hdr + 14, 2);
    if (ver != 1u || cnt == 0u || cnt > 4096u ||
        tw != static_cast<uint16_t>(kPickerThumbW) ||
        th != static_cast<uint16_t>(kPickerThumbH)) {
        std::fclose(fp);
        return false;
    }
    g_thumbPack.index.resize(cnt);
    if (std::fread(g_thumbPack.index.data(), sizeof(ThumbPackIndexEntry), cnt, fp) != cnt) {
        g_thumbPack.index.clear();
        std::fclose(fp);
        return false;
    }
    g_thumbPack.fp = fp;
    g_thumbPack.ready = true;
    char diag[128];
    std::snprintf(diag, sizeof(diag), "entries=%u bytes=%u",
                  cnt, static_cast<unsigned>(cnt * kThumbDxt1Bytes));
    appendGuestBootLine(kMoneyLogPath, "overlay-thumb-pack-ready", 0, cnt, diag);
    return true;
}

void closeThumbPack() {
    if (g_thumbPack.fp != nullptr) {
        std::fclose(g_thumbPack.fp);
        g_thumbPack.fp = nullptr;
    }
    g_thumbPack.index.clear();
    g_thumbPack.index.shrink_to_fit();
    g_thumbPack.ready = false;
    g_thumbPack.attempted = false;
}

void decodeDxt1Thumb256x116(const uint8_t* src, uint32_t* dst) {
    constexpr int kBlocksX = kPickerThumbW / 4;  // 64
    constexpr int kBlocksY = kPickerThumbH / 4;  // 29
    for (int by = 0; by < kBlocksY; ++by) {
        uint32_t* row0 = dst + (by * 4 + 0) * kPickerThumbW;
        uint32_t* row1 = dst + (by * 4 + 1) * kPickerThumbW;
        uint32_t* row2 = dst + (by * 4 + 2) * kPickerThumbW;
        uint32_t* row3 = dst + (by * 4 + 3) * kPickerThumbW;
        for (int bx = 0; bx < kBlocksX; ++bx) {
            const uint16_t c0 = static_cast<uint16_t>(src[0]) |
                                (static_cast<uint16_t>(src[1]) << 8);
            const uint16_t c1 = static_cast<uint16_t>(src[2]) |
                                (static_cast<uint16_t>(src[3]) << 8);
            const uint32_t bits = static_cast<uint32_t>(src[4]) |
                                  (static_cast<uint32_t>(src[5]) << 8) |
                                  (static_cast<uint32_t>(src[6]) << 16) |
                                  (static_cast<uint32_t>(src[7]) << 24);
            src += 8;

            const uint32_t r0 = (c0 >> 11) & 31u;
            const uint32_t g0 = (c0 >> 5) & 63u;
            const uint32_t b0 = c0 & 31u;
            const uint32_t R0 = (r0 << 3) | (r0 >> 2);
            const uint32_t G0 = (g0 << 2) | (g0 >> 4);
            const uint32_t B0 = (b0 << 3) | (b0 >> 2);

            const uint32_t r1 = (c1 >> 11) & 31u;
            const uint32_t g1 = (c1 >> 5) & 63u;
            const uint32_t b1 = c1 & 31u;
            const uint32_t R1 = (r1 << 3) | (r1 >> 2);
            const uint32_t G1 = (g1 << 2) | (g1 >> 4);
            const uint32_t B1 = (b1 << 3) | (b1 >> 2);

            uint32_t pal[4];
            pal[0] = rgbaPack(static_cast<uint8_t>(R0), static_cast<uint8_t>(G0),
                              static_cast<uint8_t>(B0), 255);
            pal[1] = rgbaPack(static_cast<uint8_t>(R1), static_cast<uint8_t>(G1),
                              static_cast<uint8_t>(B1), 255);
            if (c0 > c1) {
                pal[2] = rgbaPack(static_cast<uint8_t>((2u * R0 + R1 + 1u) / 3u),
                                  static_cast<uint8_t>((2u * G0 + G1 + 1u) / 3u),
                                  static_cast<uint8_t>((2u * B0 + B1 + 1u) / 3u), 255);
                pal[3] = rgbaPack(static_cast<uint8_t>((R0 + 2u * R1 + 1u) / 3u),
                                  static_cast<uint8_t>((G0 + 2u * G1 + 1u) / 3u),
                                  static_cast<uint8_t>((B0 + 2u * B1 + 1u) / 3u), 255);
            } else {
                pal[2] = rgbaPack(static_cast<uint8_t>((R0 + R1) >> 1),
                                  static_cast<uint8_t>((G0 + G1) >> 1),
                                  static_cast<uint8_t>((B0 + B1) >> 1), 255);
                pal[3] = rgbaPack(0, 0, 0, 255);
            }

            const int ox = bx * 4;
            row0[ox + 0] = pal[(bits >> 0) & 3u];
            row0[ox + 1] = pal[(bits >> 2) & 3u];
            row0[ox + 2] = pal[(bits >> 4) & 3u];
            row0[ox + 3] = pal[(bits >> 6) & 3u];

            row1[ox + 0] = pal[(bits >> 8) & 3u];
            row1[ox + 1] = pal[(bits >> 10) & 3u];
            row1[ox + 2] = pal[(bits >> 12) & 3u];
            row1[ox + 3] = pal[(bits >> 14) & 3u];

            row2[ox + 0] = pal[(bits >> 16) & 3u];
            row2[ox + 1] = pal[(bits >> 18) & 3u];
            row2[ox + 2] = pal[(bits >> 20) & 3u];
            row2[ox + 3] = pal[(bits >> 22) & 3u];

            row3[ox + 0] = pal[(bits >> 24) & 3u];
            row3[ox + 1] = pal[(bits >> 26) & 3u];
            row3[ox + 2] = pal[(bits >> 28) & 3u];
            row3[ox + 3] = pal[(bits >> 30) & 3u];
        }
    }
}

bool loadThumbFromPack(const char* lowerKey, size_t keyLen,
                       std::vector<uint32_t>* outPixels) {
    if (!ensureThumbPackOpen() || outPixels == nullptr) return false;
    const uint64_t h64 = thumbKeyFnv1a64(lowerKey, keyLen);
    const uint32_t c32 = thumbKeyCrc32(lowerKey, keyLen);
    const auto& idx = g_thumbPack.index;
    size_t lo = 0;
    size_t hi = idx.size();
    while (lo < hi) {
        const size_t mid = lo + ((hi - lo) >> 1);
        if (idx[mid].hash64 < h64 ||
            (idx[mid].hash64 == h64 && idx[mid].crc32 < c32)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo >= idx.size() || idx[lo].hash64 != h64 || idx[lo].crc32 != c32) {
        return false;
    }
    if (std::fseek(g_thumbPack.fp, static_cast<long>(idx[lo].dataOffset), SEEK_SET) != 0) {
        return false;
    }
    if (std::fread(g_thumbPack.dxtBuf, 1, kThumbDxt1Bytes, g_thumbPack.fp) != kThumbDxt1Bytes) {
        return false;
    }
    outPixels->resize(static_cast<size_t>(kPickerThumbW) * kPickerThumbH);
    decodeDxt1Thumb256x116(g_thumbPack.dxtBuf, outPixels->data());
    return true;
}

// Static page base-layer cache (header + 6 tabs + all 12 cards without cursor highlight)
// so intra-page D-pad/stick cursor movement only memcpy's the cached canvas and repaints
// the selected card border + bottom detail strip (instant 60 FPS responsiveness!).
struct PickerPageCache {
    bool valid{false};
    bool thumbsComplete{false};
    PickerMode mode{PickerMode::None};
    int cat{-1};
    int page{-1};
    int lang{-1};
    int actCar{-2};
    int actTrk{-2};
    int curTrackId{-2};
    char search[48]{};
    std::vector<uint32_t> pixels;
};
PickerPageCache g_pickerPageCache;

void invalidatePickerPageCache() {
    g_pickerPageCache.valid = false;
    g_pickerPageCache.thumbsComplete = false;
}

void clearPickerThumbCache() {
    g_thumbCache.clear();
    g_thumbCache.shrink_to_fit();
    g_pickerCatCountsValid = false;
    g_pickerPageCache.valid = false;
    g_pickerPageCache.pixels.clear();
    g_pickerPageCache.pixels.shrink_to_fit();
}

bool strContainsNoCase(const char* hay, const char* needle) {
    if (needle == nullptr || needle[0] == '\0') return true;
    if (hay == nullptr || hay[0] == '\0') return false;
    const size_t nlen = std::strlen(needle);
    for (const char* p = hay; *p != '\0'; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               std::tolower(static_cast<unsigned char>(p[i])) ==
                   std::tolower(static_cast<unsigned char>(needle[i]))) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool strContainsAnyNoCase(const char* hay, const char* const* toks, int n) {
    for (int i = 0; i < n; ++i) {
        if (strContainsNoCase(hay, toks[i])) return true;
    }
    return false;
}

bool carMatchesCategory(const InstalledModInfo* m, int cat) {
    if (cat == 0) return true;
    if (m == nullptr) return false;
    char key[256]{};
    std::snprintf(key, sizeof(key), "%s %s %s", m->id, m->name, m->brand);

    static constexpr const char* kAnimeToks[] = {
        "itasha", "miku", "bocchi", "saber", "initiald", "wangan",
        "asurada", "anime", "touhou", "livery_",
    };
    static constexpr const char* kChinaToks[] = {
        "xiaomi", "su7", "yu7", "lynk", "byd", "changan", "trumpchi",
        "gac_", "nio", "xpeng", "zeekr", "yangwang", "mg_", "cyberster",
        "wuling", "airev", "geely", "hongqi", "faraday", "ff91", "empow",
    };
    static constexpr const char* kRaceToks[] = {
        "gt3", "gt4", "gte", "gt2", "lmp", "lmu", "lmh", "lmdh", "f1",
        "formula", "f2004", "312t", "_cup", "tcr", "wtcr", "dtm", "nascar",
        "rally", "wrc", "drift", "race", "challenge", "corse", "trofeo",
        "992_gt3", "f50gt", "lms", "rsr", "group_4", "gr4", "gto_hellspec",
        "judd", "gt_r_gt", "296_gt", "488_gt", "720s_gt", "amg_gt", "m4_gt",
        "vantage_gt", "nsx_gt", "mustang_gt3", "cadilac_lmu", "porsche_963",
        "ferrari_499", "toyota_gr010", "peugeot_9x8", "bmw_m_hybrid",
        "valkyrie_amr", "radical", "dallara", "oreca", "cup",
    };

    const bool isAnime = strContainsAnyNoCase(
        key, kAnimeToks, static_cast<int>(sizeof(kAnimeToks) / sizeof(kAnimeToks[0])));
    const bool isChina = strContainsAnyNoCase(
        key, kChinaToks, static_cast<int>(sizeof(kChinaToks) / sizeof(kChinaToks[0])));
    const bool isRace = strContainsAnyNoCase(
        key, kRaceToks, static_cast<int>(sizeof(kRaceToks) / sizeof(kRaceToks[0])));

    switch (cat) {
        case 1: return isAnime;
        case 2: return isChina;
        case 3: return isRace;
        case 4: return !isAnime && !isRace;
        case 5: return m->isEv || (m->gears == 1);
        default: return true;
    }
}

bool trackMatchesCategory(const InstalledModInfo* m, int cat) {
    if (cat == 0) return true;
    if (m == nullptr) return false;
    char key[256]{};
    std::snprintf(key, sizeof(key), "%s %s", m->id, m->name);

    static constexpr const char* kCnToks[] = {
        "shanghai", "ningbo", "zhejiang", "zhuhai", "macau", "guangdong",
        "guangzhou", "hunan", "ordos", "goldenport", "goldcsk", "cdtf",
        "tianmen", "siming", "twisk", "sanya", "hk_", "keizer", "laodaohe",
        "ruisi", "wantrack", "jingsu", "wuyitk", "stctk", "newstk",
        "yongcheng", "fugang", "hipole", "buyanbulak", "dcv", "dream_circuit",
        "gcic", "jy_stc", "jy_wfdc", "pc_v1", "pic", "tis", "china",
    };
    static constexpr const char* kEuToks[] = {
        "nordschleife", "nurburg", "imola", "mugello", "monza", "spa",
        "silverstone", "donington", "hungaroring", "portimao", "zandvoort",
        "baku", "brands", "barcelona", "le_mans", "kyalami",
    };
    static constexpr const char* kJpToks[] = {
        "tsukuba", "fuji", "suzuka", "ebisu", "motegi", "tianmen", "siming",
        "twisk", "buyanbulak", "touge", "uphill", "downhill", "mountain",
    };
    static constexpr const char* kF1Toks[] = {
        "f1", "bahrain", "jeddah", "lasvegas", "miami", "montreal",
        "road_america", "road_atlanta", "watkins_glen", "baku",
        "hungaroring", "imola", "zandvoort", "china_2021", "shanghai",
        "sanya", "formulae", "kyalami",
    };

    switch (cat) {
        case 1: return strContainsAnyNoCase(key, kCnToks, static_cast<int>(sizeof(kCnToks) / sizeof(kCnToks[0])));
        case 2: return strContainsAnyNoCase(key, kEuToks, static_cast<int>(sizeof(kEuToks) / sizeof(kEuToks[0])));
        case 3: return strContainsAnyNoCase(key, kJpToks, static_cast<int>(sizeof(kJpToks) / sizeof(kJpToks[0])));
        case 4: return strContainsAnyNoCase(key, kF1Toks, static_cast<int>(sizeof(kF1Toks) / sizeof(kF1Toks[0])));
        default: return true;
    }
}

int countPickerCategoryItems(PickerMode mode, int cat) {
    const char* q = g_ui.pickerSearch;
    const bool hasQ = (q[0] != '\0');
    int cnt = 0;
    if (mode == PickerMode::Cars) {
        if (cat == 0 && (!hasQ || strContainsNoCase("stock garage rr3 原版", q))) {
            ++cnt;
        }
        const int n = modManagerCarCount();
        for (int i = 0; i < n; ++i) {
            const InstalledModInfo* m = modManagerCarAt(i);
            if (m == nullptr || !carMatchesCategory(m, cat)) continue;
            if (hasQ && !strContainsNoCase(m->name, q) &&
                !strContainsNoCase(m->id, q) && !strContainsNoCase(m->brand, q) &&
                !modI18nCarMatchesSearch(m->id, q)) {
                continue;
            }
            ++cnt;
        }
    } else if (mode == PickerMode::Tracks) {
        if (cat == 5) {
            const int tn = timeTrialTrackCount();
            const platform::OverlayLanguage lang = currentOverlayLang(switchPlatformSettings());
            const int langIdx = static_cast<int>(lang);
            for (int i = 0; i < tn; ++i) {
                const TimeTrialTrackEntry* te = timeTrialTrackAt(i);
                if (te == nullptr) continue;
                char idStr[24]{};
                char locName[112]{};
                std::snprintf(idStr, sizeof(idStr), "#%d", te->trackId);
                formatLocalizedStockTrackName(te->rawVenue, te->rawVariant, te->name, langIdx,
                                              locName, sizeof(locName));
                if (hasQ && !strContainsNoCase(te->name, q) && !strContainsNoCase(locName, q) &&
                    !strContainsNoCase(idStr, q)) {
                    continue;
                }
                ++cnt;
            }
        } else {
            const int n = modManagerTrackCount();
            for (int i = 0; i < n; ++i) {
                const InstalledModInfo* m = modManagerTrackAt(i);
                if (m == nullptr || !trackMatchesCategory(m, cat)) continue;
                if (hasQ && !strContainsNoCase(m->name, q) && !strContainsNoCase(m->id, q) &&
                    !modI18nTrackMatchesSearch(m->id, q)) {
                    continue;
                }
                ++cnt;
            }
        }
    }
    return cnt;
}

void rebuildPickerItems(bool focusActiveItem) {
    g_pickerItems.clear();
    invalidatePickerPageCache();
    // Refresh cached category tab counts once per open / filter / search change
    // instead of scanning all 242 cars / 475 tracks 6x on every cursor move!
    for (int ci = 0; ci < kPickerCatCount; ++ci) {
        g_pickerCatCounts[ci] = countPickerCategoryItems(g_ui.pickerMode, ci);
    }
    g_pickerCatCountsValid = true;
    const char* q = g_ui.pickerSearch;
    const bool hasQ = (q[0] != '\0');
    const int cat = g_ui.pickerCat;
    int activePos = -1;

    if (g_ui.pickerMode == PickerMode::Cars) {
        const int actCarIdx = modManagerActiveCarIndex();
        if (cat == 0 && (!hasQ || strContainsNoCase("stock garage rr3 原版", q))) {
            if (actCarIdx < 0) activePos = 0;
            g_pickerItems.push_back(-1);
        }
        const int n = modManagerCarCount();
        for (int i = 0; i < n; ++i) {
            const InstalledModInfo* m = modManagerCarAt(i);
            if (m == nullptr || !carMatchesCategory(m, cat)) continue;
            if (hasQ && !strContainsNoCase(m->name, q) &&
                !strContainsNoCase(m->id, q) && !strContainsNoCase(m->brand, q) &&
                !modI18nCarMatchesSearch(m->id, q)) {
                continue;
            }
            if (i == actCarIdx) activePos = static_cast<int>(g_pickerItems.size());
            g_pickerItems.push_back(i);
        }
    } else if (g_ui.pickerMode == PickerMode::Tracks) {
        if (cat == 5) {
            const int curTrackId = switchPlatformSettings().timeTrialTrackId;
            const int tn = timeTrialTrackCount();
            const platform::OverlayLanguage lang = currentOverlayLang(switchPlatformSettings());
            const int langIdx = static_cast<int>(lang);
            for (int i = 0; i < tn; ++i) {
                const TimeTrialTrackEntry* te = timeTrialTrackAt(i);
                if (te == nullptr) continue;
                char idStr[24]{};
                char locName[112]{};
                std::snprintf(idStr, sizeof(idStr), "#%d", te->trackId);
                formatLocalizedStockTrackName(te->rawVenue, te->rawVariant, te->name, langIdx,
                                              locName, sizeof(locName));
                if (hasQ && !strContainsNoCase(te->name, q) && !strContainsNoCase(locName, q) &&
                    !strContainsNoCase(idStr, q)) {
                    continue;
                }
                if (te->trackId == curTrackId) {
                    activePos = static_cast<int>(g_pickerItems.size());
                }
                g_pickerItems.push_back(i);
            }
        } else {
            const int actTrkIdx = modManagerActiveTrackIndex();
            const int n = modManagerTrackCount();
            for (int i = 0; i < n; ++i) {
                const InstalledModInfo* m = modManagerTrackAt(i);
                if (m == nullptr || !trackMatchesCategory(m, cat)) continue;
                if (hasQ && !strContainsNoCase(m->name, q) && !strContainsNoCase(m->id, q) &&
                    !modI18nTrackMatchesSearch(m->id, q)) {
                    continue;
                }
                if (i == actTrkIdx) activePos = static_cast<int>(g_pickerItems.size());
                g_pickerItems.push_back(i);
            }
        }
    }

    if (g_pickerItems.empty()) {
        g_ui.pickerCursor = 0;
    } else if (focusActiveItem && activePos >= 0) {
        g_ui.pickerCursor = activePos;
    } else if (g_ui.pickerCursor < 0) {
        g_ui.pickerCursor = 0;
    } else if (g_ui.pickerCursor >= static_cast<int>(g_pickerItems.size())) {
        g_ui.pickerCursor = static_cast<int>(g_pickerItems.size()) - 1;
    }
}

void openVisualPicker(PickerMode mode, int cat, int pageOverride = -1) {
    g_ui.pickerMode = mode;
    g_ui.pickerCat = (cat >= 0 && cat < kPickerCatCount) ? cat : 0;
    g_ui.pickerSearch[0] = '\0';
    g_ui.pickerCursor = 0;
    rebuildPickerItems(pageOverride < 0);
    if (pageOverride >= 0 && !g_pickerItems.empty()) {
        const int target = pageOverride * kPickerPerPage;
        g_ui.pickerCursor = (target < static_cast<int>(g_pickerItems.size()))
                                ? target
                                : (static_cast<int>(g_pickerItems.size()) - 1);
    }
    g_ui.dirty = true;
}

void closeVisualPicker() {
    g_ui.pickerMode = PickerMode::None;
    g_pickerItems.clear();
    // Free the 3.06 MiB full-page snapshot when leaving the picker, but KEEP
    // the 48-entry decoded thumbnail LRU cache warm so reopening is instant!
    g_pickerPageCache.valid = false;
    g_pickerPageCache.thumbsComplete = false;
    g_pickerPageCache.pixels.clear();
    g_pickerPageCache.pixels.shrink_to_fit();
    g_ui.dirty = true;
}

bool loadThumbPng256x116(const char* path, std::vector<uint32_t>* outPixels) {
    if (path == nullptr || path[0] == '\0' || outPixels == nullptr) return false;
    std::FILE* fp = std::fopen(path, "rb");
    if (fp == nullptr) return false;

    png_byte sig[8] = {0};
    if (std::fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
        std::fclose(fp);
        return false;
    }
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr,
                                             nullptr, nullptr);
    if (png == nullptr) {
        std::fclose(fp);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (info == nullptr) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        std::fclose(fp);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(fp);
        return false;
    }
    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    const png_uint_32 w = png_get_image_width(png, info);
    const png_uint_32 h = png_get_image_height(png, info);
    const png_byte colorType = png_get_color_type(png, info);
    const png_byte bitDepth = png_get_bit_depth(png, info);
    if (w == 0 || h == 0 || w > 2048 || h > 2048) {
        png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(fp);
        return false;
    }
    if (bitDepth == 16) png_set_strip_16(png);
    if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) {
        png_set_expand_gray_1_2_4_to_8(png);
    }
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (colorType == PNG_COLOR_TYPE_RGB || colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    png_read_update_info(png, info);

    std::vector<uint8_t> raw(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    std::vector<png_bytep> rows(h);
    for (png_uint_32 y = 0; y < h; ++y) {
        rows[y] = raw.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
    }
    png_read_image(png, rows.data());
    png_destroy_read_struct(&png, &info, nullptr);
    std::fclose(fp);

    outPixels->resize(static_cast<size_t>(kPickerThumbW) * kPickerThumbH);
    if (w == static_cast<png_uint_32>(kPickerThumbW) &&
        h == static_cast<png_uint_32>(kPickerThumbH)) {
        std::memcpy(outPixels->data(), raw.data(),
                    outPixels->size() * sizeof(uint32_t));
    } else {
        for (int dy = 0; dy < kPickerThumbH; ++dy) {
            const int sy = static_cast<int>((static_cast<uint64_t>(dy) * h) /
                                            static_cast<uint64_t>(kPickerThumbH));
            for (int dx = 0; dx < kPickerThumbW; ++dx) {
                const int sx = static_cast<int>((static_cast<uint64_t>(dx) * w) /
                                                static_cast<uint64_t>(kPickerThumbW));
                const uint8_t* p = raw.data() +
                                   (static_cast<size_t>(sy) * w + sx) * 4u;
                (*outPixels)[static_cast<size_t>(dy) * kPickerThumbW + dx] =
                    rgbaPack(p[0], p[1], p[2], 255);
            }
        }
    }
    return true;
}

const uint32_t* getCachedModThumb(const InstalledModInfo* mod, bool isTrack) {
    if (mod == nullptr || mod->id[0] == '\0') return nullptr;

    // Build normalized lookup key: "c:<id>" or "t:<id>" (ASCII lowercase).
    char key[128]{};
    key[0] = isTrack ? 't' : 'c';
    key[1] = ':';
    size_t keyLen = 2;
    for (size_t i = 0; mod->id[i] != '\0' && keyLen + 1 < sizeof(key); ++i) {
        key[keyLen++] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(mod->id[i])));
    }
    key[keyLen] = '\0';
    ++g_thumbUseClock;

    for (auto& e : g_thumbCache) {
        if (std::strcmp(e.key, key) == 0) {
            e.lastUsed = g_thumbUseClock;
            ++g_pickerFrameCacheHits;
            return e.ok ? e.pixels.data() : nullptr;
        }
    }

    auto allocSlot = [&]() -> PickerThumbEntry* {
        if (g_thumbCache.size() < kMaxPickerThumbCache) {
            g_thumbCache.emplace_back();
            return &g_thumbCache.back();
        }
        size_t lruIdx = 0;
        for (size_t i = 1; i < g_thumbCache.size(); ++i) {
            if (g_thumbCache[i].lastUsed < g_thumbCache[lruIdx].lastUsed) {
                lruIdx = i;
            }
        }
        return &g_thumbCache[lruIdx];
    };

    // Fast path: built-in RomFS/DLC mods read directly from pre-baked BC1/DXT1
    // mod_thumbs.bin (~0.1 ms each) with ZERO stat() probing, ZERO libpng, and
    // ZERO progressive 1-by-1 throttling — all 12 cards appear on Frame 1!
    const bool isSdOverride = (std::strncmp(mod->rootPath, "sdmc:", 5) == 0);
    if (!isSdOverride) {
        PickerThumbEntry* slot = allocSlot();
        if (loadThumbFromPack(key, keyLen, &slot->pixels)) {
            std::snprintf(slot->key, sizeof(slot->key), "%s", key);
            slot->lastUsed = g_thumbUseClock;
            slot->ok = true;
            ++g_pickerFramePackHits;
            return slot->pixels.data();
        }
        // Not in pack (rare); fall through to PNG decode without wasting an empty entry
        slot->key[0] = '\0';
        slot->ok = false;
    }

    // Fallback for custom SD-card MODs (or SD hotfix overrides): load preview.png.
    if (g_pickerDecodeBudgetLeft <= 0) {
        g_pickerHasPendingThumbs = true;
        return nullptr;
    }
    --g_pickerDecodeBudgetLeft;

    char fullPath[320]{};
    const bool resolved = isTrack
        ? modManagerResolveTrackAuxFile(mod, "preview.png", fullPath, sizeof(fullPath))
        : modManagerResolveCarAuxFile(mod, "preview.png", fullPath, sizeof(fullPath));
    if (!resolved) {
        std::snprintf(fullPath, sizeof(fullPath), "%s/preview.png", mod->rootPath);
    }

    PickerThumbEntry* slot = allocSlot();
    std::snprintf(slot->key, sizeof(slot->key), "%s", key);
    slot->lastUsed = g_thumbUseClock;
    slot->ok = loadThumbPng256x116(fullPath, &slot->pixels);
    if (!slot->ok && isSdOverride) {
        // If SD mod directory lacks preview.png, still fall back to pack!
        slot->ok = loadThumbFromPack(key, keyLen, &slot->pixels);
        if (slot->ok) ++g_pickerFramePackHits;
    } else if (slot->ok) {
        ++g_pickerFramePngLoads;
    }
    if (!slot->ok) {
        slot->pixels.clear();
        return nullptr;
    }
    return slot->pixels.data();
}

void blitThumb256x116(uint32_t* dst, int cw, int ch, int x, int y,
                      const uint32_t* src) {
    if (src == nullptr) return;
    for (int ry = 0; ry < kPickerThumbH; ++ry) {
        const int py = y + ry;
        if (py < 0 || py >= ch) continue;
        uint32_t* dstRow = dst + py * cw + x;
        const uint32_t* srcRow = src + ry * kPickerThumbW;
        const int copyW = (x + kPickerThumbW > cw) ? (cw - x) : kPickerThumbW;
        if (copyW > 0 && x >= 0) {
            std::memcpy(dstRow, srcRow, static_cast<size_t>(copyW) * sizeof(uint32_t));
        }
    }
}

void paintProceduralStockCarThumb(uint32_t* buf, int cw, int ch, int x, int y,
                                  platform::OverlayLanguage lang) {
    for (int ry = 0; ry < kPickerThumbH; ++ry) {
        const int t = (ry * 255) / kPickerThumbH;
        const uint8_t r = static_cast<uint8_t>(18 + (t * 14) / 255);
        const uint8_t g = static_cast<uint8_t>(32 + (t * 28) / 255);
        const uint8_t b = static_cast<uint8_t>(56 + (t * 40) / 255);
        uint32_t* row = buf + (y + ry) * cw + x;
        for (int rx = 0; rx < kPickerThumbW; ++rx) {
            // Subtle racing stripe accent on the right
            const int diag = rx + ry;
            uint8_t rr = r, gg = g, bb = b;
            if ((diag >= 198 && diag <= 212) || (diag >= 220 && diag <= 228)) {
                rr = static_cast<uint8_t>(std::min(255, rr + 34));
                gg = static_cast<uint8_t>(std::min(255, gg + 46));
                bb = static_cast<uint8_t>(std::min(255, bb + 64));
            }
            row[rx] = rgbaPack(rr, gg, bb, 255);
        }
    }
    fillRect(buf, cw, ch, x, y + kPickerThumbH - 3, kPickerThumbW, 3,
             rgbaPack(96, 215, 255, 255));
    drawTextCenterPx(buf, cw, ch, x + kPickerThumbW / 2, y + 34,
                     "REAL RACING 3", 20, rgbaPack(240, 246, 255, 255),
                     rgbaPack(0, 0, 0, 210));
    drawTextCenterPx(buf, cw, ch, x + kPickerThumbW / 2, y + 64,
                     loc4(lang, "使用原版车库车辆", "使用原版車庫車輛",
                          "USE STOCK GARAGE CAR", "標準ガレージ車両を使用"),
                     14, rgbaPack(140, 220, 255, 255), rgbaPack(0, 0, 0, 195));
}

// 0=Day/Noon, 1=Morning/Dawn, 2=Sunset/Evening, 3=Night, 4=Overcast, 5=Afternoon
int detectTrackTod(const char* name) {
    if (name == nullptr) return 0;
    if (strContainsNoCase(name, "night") || strContainsNoCase(name, "夜")) return 3;
    if (strContainsNoCase(name, "sunset") || strContainsNoCase(name, "evening") ||
        strContainsNoCase(name, "dusk") || strContainsNoCase(name, "黄昏")) return 2;
    if (strContainsNoCase(name, "morning") || strContainsNoCase(name, "dawn") ||
        strContainsNoCase(name, "清晨")) return 1;
    if (strContainsNoCase(name, "overcast") || strContainsNoCase(name, "阴")) return 4;
    if (strContainsNoCase(name, "afternoon") || strContainsNoCase(name, "午后")) return 5;
    return 0;
}

inline void blendPixelSafe(uint32_t* buf, int cw, int ch, int px, int py,
                           uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (px < 0 || py < 0 || px >= cw || py >= ch || sa == 0) return;
    uint32_t& dst = buf[py * cw + px];
    if (sa == 255) {
        dst = rgbaPack(sr, sg, sb, 255);
        return;
    }
    const uint32_t dr = dst & 0xFFu;
    const uint32_t dg = (dst >> 8) & 0xFFu;
    const uint32_t db = (dst >> 16) & 0xFFu;
    const uint32_t a = sa;
    const uint32_t inv = 255u - a;
    const uint8_t nr = static_cast<uint8_t>((sr * a + dr * inv) / 255u);
    const uint8_t ng = static_cast<uint8_t>((sg * a + dg * inv) / 255u);
    const uint8_t nb = static_cast<uint8_t>((sb * a + db * inv) / 255u);
    dst = rgbaPack(nr, ng, nb, 255);
}

void drawAaSegment(uint32_t* buf, int cw, int ch, int clipX, int clipY, int clipW, int clipH,
                   float x0, float y0, float x1, float y1, float radius,
                   uint8_t r, uint8_t g, uint8_t b, uint8_t alpha) {
    const float outer = radius + 1.0f;
    const float outerSq = outer * outer;
    const float innerSq = radius * radius;
    const float pad = outer + 0.2f;
    int minX = std::max(clipX, static_cast<int>(std::floor(std::min(x0, x1) - pad)));
    int maxX = std::min(clipX + clipW - 1, static_cast<int>(std::ceil(std::max(x0, x1) + pad)));
    int minY = std::max(clipY, static_cast<int>(std::floor(std::min(y0, y1) - pad)));
    int maxY = std::min(clipY + clipH - 1, static_cast<int>(std::ceil(std::max(y0, y1) + pad)));
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float lenSq = dx * dx + dy * dy;
    const float invLenSq = (lenSq > 1e-4f) ? (1.0f / lenSq) : 0.0f;
    for (int py = minY; py <= maxY; ++py) {
        const float fy = static_cast<float>(py) + 0.5f;
        const float fy0 = fy - y0;
        for (int px = minX; px <= maxX; ++px) {
            const float fx = static_cast<float>(px) + 0.5f;
            float t = ((fx - x0) * dx + fy0 * dy) * invLenSq;
            if (t < 0.0f) t = 0.0f;
            else if (t > 1.0f) t = 1.0f;
            const float ex = fx - (x0 + t * dx);
            const float ey = fy - (y0 + t * dy);
            const float distSq = ex * ex + ey * ey;
            if (distSq >= outerSq) continue;
            if (distSq <= innerSq) {
                blendPixelSafe(buf, cw, ch, px, py, r, g, b, alpha);
            } else {
                const float cov = outer - std::sqrt(distSq);
                const uint8_t a = static_cast<uint8_t>(static_cast<float>(alpha) * cov);
                blendPixelSafe(buf, cw, ch, px, py, r, g, b, a);
            }
        }
    }
}

void paintProceduralStockTrackThumb(uint32_t* buf, int cw, int ch, int x, int y,
                                    const TimeTrialTrackEntry* te,
                                    platform::OverlayLanguage lang) {
    const int tod = detectTrackTod(te != nullptr ? te->name : "");
    // Clean motorsport CAD telemetry background themed by Time of Day
    uint8_t topR = 16, topG = 34, topB = 64;
    uint8_t botR = 12, botG = 18, botB = 30;
    uint8_t glowR = 64, glowG = 196, glowB = 255;
    uint8_t coreR = 232, coreG = 246, coreB = 255;
    if (tod == 1) {  // Morning
        topR = 46; topG = 38; topB = 60;
        botR = 22; botG = 18; botB = 28;
        glowR = 255; glowG = 196; glowB = 96;
        coreR = 255; coreG = 244; coreB = 216;
    } else if (tod == 2) {  // Sunset / Evening
        topR = 58; topG = 24; topB = 46;
        botR = 20; botG = 14; botB = 26;
        glowR = 255; glowG = 128; glowB = 64;
        coreR = 255; coreG = 236; coreB = 214;
    } else if (tod == 3) {  // Night
        topR = 8; topG = 14; topB = 34;
        botR = 6; botG = 8; botB = 18;
        glowR = 96; glowG = 168; glowB = 255;
        coreR = 220; coreG = 238; coreB = 255;
    } else if (tod == 4) {  // Overcast
        topR = 28; topG = 34; topB = 44;
        botR = 14; botG = 18; botB = 24;
        glowR = 168; glowG = 196; glowB = 220;
        coreR = 238; coreG = 244; coreB = 250;
    } else if (tod == 5) {  // Afternoon
        topR = 22; topG = 42; topB = 70;
        botR = 14; botG = 20; botB = 30;
        glowR = 84; glowG = 212; glowB = 248;
        coreR = 240; coreG = 248; coreB = 255;
    }

    for (int ry = 0; ry < kPickerThumbH; ++ry) {
        uint32_t* row = buf + (y + ry) * cw + x;
        const int t = (ry * 255) / kPickerThumbH;
        const uint8_t r = static_cast<uint8_t>(topR + ((botR - topR) * t) / 255);
        const uint8_t g = static_cast<uint8_t>(topG + ((botG - topG) * t) / 255);
        const uint8_t b = static_cast<uint8_t>(topB + ((botB - topB) * t) / 255);
        const bool hGrid = (ry > 0 && (ry % 24) == 0);
        for (int rx = 0; rx < kPickerThumbW; ++rx) {
            const bool vGrid = (rx > 0 && (rx % 24) == 0);
            if (hGrid || vGrid) {
                row[rx] = rgbaPack(static_cast<uint8_t>(std::min(255, r + 14)),
                                   static_cast<uint8_t>(std::min(255, g + 18)),
                                   static_cast<uint8_t>(std::min(255, b + 24)), 255);
            } else {
                row[rx] = rgbaPack(r, g, b, 255);
            }
        }
    }

    const StockTrackLayoutData* layout =
        (te != nullptr) ? findStockTrackLayout(te->rawVenue, te->rawVariant, te->name) : nullptr;
    if (layout != nullptr) {
        // Fit real 64-point circuit spline cleanly inside thumbnail with margin for badges
        float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
        for (int i = 0; i < kStockTrackPolyPts; ++i) {
            const float px = static_cast<float>(layout->pts[i * 2]);
            const float py = static_cast<float>(layout->pts[i * 2 + 1]);
            if (px < minX) minX = px;
            if (px > maxX) maxX = px;
            if (py < minY) minY = py;
            if (py > maxY) maxY = py;
        }
        const float spanX = std::max(10.0f, maxX - minX);
        const float spanY = std::max(10.0f, maxY - minY);
        const float padLeft = 22.0f;
        const float padRight = 22.0f;
        const float padTop = 26.0f;
        const float padBot = 14.0f;
        const float boxW = static_cast<float>(kPickerThumbW) - padLeft - padRight;
        const float boxH = static_cast<float>(kPickerThumbH) - padTop - padBot;
        const float scale = std::min(boxW / spanX, boxH / spanY);
        const float cx = static_cast<float>(x) + padLeft + boxW * 0.5f;
        const float cy = static_cast<float>(y) + padTop + boxH * 0.5f;
        const float midX = 0.5f * (minX + maxX);
        const float midY = 0.5f * (minY + maxY);

        float sx[kStockTrackPolyPts];
        float sy[kStockTrackPolyPts];
        for (int i = 0; i < kStockTrackPolyPts; ++i) {
            sx[i] = cx + (static_cast<float>(layout->pts[i * 2]) - midX) * scale;
            sy[i] = cy + (static_cast<float>(layout->pts[i * 2 + 1]) - midY) * scale;
        }
        // Pass 1: Soft atmospheric glow halo along track silhouette
        for (int i = 0; i < kStockTrackPolyPts; ++i) {
            const int j = (i + 1) % kStockTrackPolyPts;
            drawAaSegment(buf, cw, ch, x, y, kPickerThumbW, kPickerThumbH,
                          sx[i], sy[i], sx[j], sy[j], 4.8f, glowR, glowG, glowB, 52);
        }
        // Pass 2: Dark contrast asphalt outline
        for (int i = 0; i < kStockTrackPolyPts; ++i) {
            const int j = (i + 1) % kStockTrackPolyPts;
            drawAaSegment(buf, cw, ch, x, y, kPickerThumbW, kPickerThumbH,
                          sx[i], sy[i], sx[j], sy[j], 2.9f, 8, 12, 20, 220);
        }
        // Pass 3: Razor-sharp glowing circuit ribbon
        for (int i = 0; i < kStockTrackPolyPts; ++i) {
            const int j = (i + 1) % kStockTrackPolyPts;
            drawAaSegment(buf, cw, ch, x, y, kPickerThumbW, kPickerThumbH,
                          sx[i], sy[i], sx[j], sy[j], 1.65f, coreR, coreG, coreB, 255);
        }
        // Start/Finish perpendicular crimson-gold gate bar + direction arrow at pt 0 -> pt 2
        const float fdx = sx[2] - sx[0];
        const float fdy = sy[2] - sy[0];
        const float flen = std::sqrt(fdx * fdx + fdy * fdy);
        if (flen > 0.5f) {
            const float ux = fdx / flen;
            const float uy = fdy / flen;
            const float nx = -uy;
            const float ny = ux;
            drawAaSegment(buf, cw, ch, x, y, kPickerThumbW, kPickerThumbH,
                          sx[0] - nx * 6.5f, sy[0] - ny * 6.5f,
                          sx[0] + nx * 6.5f, sy[0] + ny * 6.5f,
                          1.9f, 255, 64, 68, 255);
            // Direction chevron just ahead of S/F
            const float ax = sx[0] + ux * 8.5f;
            const float ay = sy[0] + uy * 8.5f;
            drawAaSegment(buf, cw, ch, x, y, kPickerThumbW, kPickerThumbH,
                          ax, ay, ax - ux * 4.5f + nx * 3.5f, ay - uy * 4.5f + ny * 3.5f,
                          1.3f, 255, 214, 72, 255);
            drawAaSegment(buf, cw, ch, x, y, kPickerThumbW, kPickerThumbH,
                          ax, ay, ax - ux * 4.5f - nx * 3.5f, ay - uy * 4.5f - ny * 3.5f,
                          1.3f, 255, 214, 72, 255);
        }
    } else {
        // Fallback label if an unknown track ID has no spline entry
        const char* todTxt =
            tod == 3 ? loc4(lang, "夜间赛道", "夜間賽道", "NIGHT", "夜間")
                     : (tod == 2 ? loc4(lang, "黄昏落日", "黃昏落日", "SUNSET", "夕暮れ")
                                 : (tod == 1 ? loc4(lang, "清晨破晓", "清晨破曉", "MORNING", "早朝")
                                             : (tod == 4 ? loc4(lang, "阴天多云", "陰天多雲", "OVERCAST", "曇天")
                                                         : (tod == 5 ? loc4(lang, "午后晴空", "午後晴空", "AFTERNOON", "午後")
                                                                     : loc4(lang, "正午晴昼", "正午晴晝", "DAYTIME", "正午")))));
        drawTextCenterPx(buf, cw, ch, x + kPickerThumbW / 2, y + kPickerThumbH / 2 - 8,
                         todTxt, 15, rgbaPack(235, 242, 255, 255),
                         rgbaPack(0, 0, 0, 200));
    }
}

const uint32_t* getCachedStockTrackThumb(const TimeTrialTrackEntry* te,
                                         platform::OverlayLanguage lang) {
    if (te == nullptr) return nullptr;
    const int tod = detectTrackTod(te->name);
    char key[96]{};
    std::snprintf(key, sizeof(key), "stocktrack:%d:%d:%d",
                  te->trackId, tod, static_cast<int>(lang));
    ++g_thumbUseClock;
    for (auto& e : g_thumbCache) {
        if (std::strcmp(e.key, key) == 0) {
            e.lastUsed = g_thumbUseClock;
            ++g_pickerFrameCacheHits;
            return e.ok ? e.pixels.data() : nullptr;
        }
    }
    // Render all 12 procedural stock track cards immediately in ONE frame (fast
    // squared-distance AA eliminates the old 6-frame 1-by-1 progressive pop-in!).
    PickerThumbEntry* slot = nullptr;
    if (g_thumbCache.size() < kMaxPickerThumbCache) {
        g_thumbCache.emplace_back();
        slot = &g_thumbCache.back();
    } else {
        size_t lruIdx = 0;
        for (size_t i = 1; i < g_thumbCache.size(); ++i) {
            if (g_thumbCache[i].lastUsed < g_thumbCache[lruIdx].lastUsed) {
                lruIdx = i;
            }
        }
        slot = &g_thumbCache[lruIdx];
    }
    std::snprintf(slot->key, sizeof(slot->key), "%s", key);
    slot->lastUsed = g_thumbUseClock;
    slot->pixels.assign(static_cast<size_t>(kPickerThumbW) * kPickerThumbH, 0u);
    paintProceduralStockTrackThumb(slot->pixels.data(), kPickerThumbW, kPickerThumbH,
                                   0, 0, te, lang);
    slot->ok = true;
    ++g_pickerFramePackHits;
    return slot->pixels.data();
}

void paintProceduralFallbackModThumb(uint32_t* buf, int cw, int ch, int x, int y,
                                     const char* title, bool isTrack) {
    for (int ry = 0; ry < kPickerThumbH; ++ry) {
        const int t = (ry * 255) / kPickerThumbH;
        const uint8_t r = static_cast<uint8_t>((isTrack ? 22 : 34) + (t * 16) / 255);
        const uint8_t g = static_cast<uint8_t>((isTrack ? 42 : 28) + (t * 22) / 255);
        const uint8_t b = static_cast<uint8_t>((isTrack ? 58 : 54) + (t * 28) / 255);
        uint32_t* row = buf + (y + ry) * cw + x;
        for (int rx = 0; rx < kPickerThumbW; ++rx) {
            row[rx] = rgbaPack(r, g, b, 255);
        }
    }
    drawTextClippedPx(buf, cw, ch, x + 12, y + 48,
                      title != nullptr ? title : "MOD", 16, kPickerThumbW - 24,
                      rgbaPack(230, 238, 252, 255), rgbaPack(0, 0, 0, 200));
}

void equipSelectedPickerItem(bool launchAfter, unsigned long long /*frame*/) {
    if (g_pickerItems.empty() || g_ui.pickerCursor < 0 ||
        g_ui.pickerCursor >= static_cast<int>(g_pickerItems.size())) {
        return;
    }
    const platform::OverlayLanguage lang =
        currentOverlayLang(switchPlatformSettings());
    const int itemVal = g_pickerItems[static_cast<size_t>(g_ui.pickerCursor)];
    platform::SwitchSettings s = switchPlatformSettings();

    if (g_ui.pickerMode == PickerMode::Cars) {
        modManagerSetActiveCarIndex(itemVal, true);
        const InstalledModInfo* m = modManagerActiveCar();
        if (m != nullptr) {
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          loc4(lang, "已装备车辆MOD: %s", "已裝備車輛MOD: %s",
                               "EQUIPPED CAR MOD: %s", "車両MOD装備: %s"),
                          localizedModCarName(m->id, m->name, static_cast<int>(lang)));
        } else {
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          loc4(lang, "已切换为原版车库车辆", "已切換為原版車庫車輛",
                               "EQUIPPED STOCK GARAGE CAR", "標準ガレージ車両に変更"));
        }
        g_ui.statusIsError = false;
    } else if (g_ui.pickerMode == PickerMode::Tracks) {
        if (g_ui.pickerCat == 5) {
            // Stock RR3 track selected -> clear AC track mod override & select RR3 trackId
            if (modManagerActiveTrackIndex() >= 0) {
                modManagerSetActiveTrackIndex(-1, true);
                timeTrialRefreshTrackCatalog();
            }
            const TimeTrialTrackEntry* te = timeTrialTrackAt(itemVal);
            if (te != nullptr) {
                s = switchPlatformSettings();
                s.timeTrialTrackId = te->trackId;
                updateSwitchPlatformSettings(s, true);
                char locName[112]{};
                formatLocalizedStockTrackName(te->rawVenue, te->rawVariant, te->name,
                                              static_cast<int>(lang), locName, sizeof(locName));
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "已选原版赛道: [#%d] %s",
                                   "已選原版賽道: [#%d] %s",
                                   "TRACK: [#%d] %s",
                                   "コース選択: [#%d] %s"),
                              te->trackId, locName);
                g_ui.statusIsError = false;
            }
        } else {
            modManagerSetActiveTrackIndex(itemVal, true);
            timeTrialRefreshTrackCatalog();
            const InstalledModInfo* m = modManagerActiveTrack();
            if (m != nullptr) {
                if (m->donorTrackId >= 0) {
                    s = switchPlatformSettings();
                    s.timeTrialTrackId = m->donorTrackId;
                    updateSwitchPlatformSettings(s, true);
                }
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "已装备赛道MOD: %s (#%d)",
                                   "已裝備賽道MOD: %s (#%d)",
                                   "EQUIPPED TRACK MOD: %s (#%d)",
                                   "コースMOD装備: %s (#%d)"),
                              localizedModTrackName(m->id, m->name, static_cast<int>(lang)),
                              m->donorTrackId);
                g_ui.statusIsError = false;
            }
        }
    }

    closeVisualPicker();
    if (launchAfter) {
        s = switchPlatformSettings();
        customRaceRequestLaunch(s.timeTrialTrackId, s.customRaceMode,
                                s.customRaceLaps, s.customRaceOpponents,
                                s.customRaceGridPos, s.timeTrialAutoModCar,
                                s.customRaceDrafting, s.customRaceOpponentPreset,
                                s.customRaceOpponentIds);
        g_ui.open = false;
        std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg), "%s",
                      loc4(lang, "已装备并立即启动赛事...",
                           "已裝備並立即啟動賽事...",
                           "EQUIPPED - LAUNCHING RACE...",
                           "装備完了・レース開始中..."));
        g_ui.toastFramesRemaining = 150;
    }
    g_ui.dirty = true;
}

void paintVisualPicker() {
    const platform::SwitchSettings& s = switchPlatformSettings();
    const platform::OverlayLanguage lang = currentOverlayLang(s);
    g_renderLang = lang;
    g_pickerDecodeBudgetLeft = kPickerPngFallbackBudgetPerFrame;
    g_pickerHasPendingThumbs = false;
    g_pickerFramePackHits = 0;
    g_pickerFrameCacheHits = 0;
    g_pickerFramePngLoads = 0;

    const uint32_t shadow = rgbaPack(0, 0, 0, 210);
    const uint32_t accentGold = rgbaPack(255, 208, 64, 255);
    const uint32_t accentCyan = rgbaPack(96, 215, 255, 255);
    const uint32_t accentGreen = rgbaPack(86, 232, 132, 255);
    const uint32_t accentOrange = rgbaPack(255, 168, 76, 255);
    const uint32_t textWhite = rgbaPack(246, 249, 255, 255);
    const uint32_t textDim = rgbaPack(168, 184, 210, 255);

    const bool isCars = (g_ui.pickerMode == PickerMode::Cars);
    const uint32_t themeCol = isCars ? accentCyan : accentGreen;
    const int totalItems = static_cast<int>(g_pickerItems.size());
    const int totalPages = (totalItems > 0) ? ((totalItems + kPickerPerPage - 1) / kPickerPerPage) : 1;
    const int curPage = (totalItems > 0) ? (g_ui.pickerCursor / kPickerPerPage) : 0;
    const int actCarIdx = modManagerActiveCarIndex();
    const int actTrkIdx = modManagerActiveTrackIndex();
    const int curTrackId = s.timeTrialTrackId;

    constexpr int kCardW = 270;
    constexpr int kCardH = 156;
    constexpr int kGapX = 16;
    constexpr int kGapY = 12;
    constexpr int kGridX0 = 16;
    constexpr int kGridY0 = 100;

    // Fast path: reuse cached static page base canvas on intra-page cursor movement!
    const bool pageCacheHit =
        g_pickerPageCache.valid && g_pickerPageCache.thumbsComplete &&
        g_pickerPageCache.mode == g_ui.pickerMode &&
        g_pickerPageCache.cat == g_ui.pickerCat &&
        g_pickerPageCache.page == curPage &&
        g_pickerPageCache.lang == static_cast<int>(lang) &&
        g_pickerPageCache.actCar == actCarIdx &&
        g_pickerPageCache.actTrk == actTrkIdx &&
        g_pickerPageCache.curTrackId == curTrackId &&
        std::strcmp(g_pickerPageCache.search, g_ui.pickerSearch) == 0 &&
        g_pickerPageCache.pixels.size() == static_cast<size_t>(kPickerW) * kPickerH;

    if (pageCacheHit) {
        g_canvas = g_pickerPageCache.pixels;
    } else {
        g_canvas.assign(static_cast<size_t>(kPickerW) * kPickerH,
                        rgbaPack(10, 14, 24, 246));
    }
    uint32_t* buf = g_canvas.data();

    if (!pageCacheHit) {
        // Outer frame + header bar
        drawBorder(buf, kPickerW, kPickerH, 0, 0, kPickerW, kPickerH, 3, accentGold);
        fillRect(buf, kPickerW, kPickerH, 3, 3, kPickerW - 6, 50,
                 rgbaPack(18, 28, 48, 252));
        fillRect(buf, kPickerW, kPickerH, 3, 53, kPickerW - 6, 2, themeCol);

        const char* titleTxt = isCars
            ? loc4(lang, "车辆图形浏览器", "車輛圖形瀏覽器", "CAR VISUAL BROWSER", "車両ビジュアル選択")
            : loc4(lang, "赛道图形浏览器", "賽道圖形瀏覽器", "TRACK VISUAL BROWSER", "コースビジュアル選択");
        drawTextPx(buf, kPickerW, kPickerH, 20, 14, titleTxt, 22, themeCol, shadow);

        // Search chip if active
        if (g_ui.pickerSearch[0] != '\0') {
            char searchPill[96]{};
            std::snprintf(searchPill, sizeof(searchPill),
                          loc4(lang, "筛选: \"%s\" (X修改 / -清除)",
                               "篩選: \"%s\" (X修改 / -清除)",
                               "FILTER: \"%s\" (X:EDIT / -:CLR)",
                               "検索: \"%s\" (X編集 / -解除)"),
                          g_ui.pickerSearch);
            const int pw = measureTextPx(searchPill, 14) + 20;
            fillRect(buf, kPickerW, kPickerH, 250, 14, pw, 26, rgbaPack(36, 82, 132, 240));
            drawBorder(buf, kPickerW, kPickerH, 250, 14, pw, 26, 1, accentCyan);
            drawTextPx(buf, kPickerW, kPickerH, 260, 19, searchPill, 14, textWhite, shadow);
        }

        char pageBuf[96]{};
        std::snprintf(pageBuf, sizeof(pageBuf),
                      loc4(lang, "第 %d / %d 页  ·  共 %d 项",
                           "第 %d / %d 頁  ·  共 %d 項",
                           "PAGE %d / %d  ·  %d ITEMS",
                           "%d / %d ページ  ·  全 %d 件"),
                      curPage + 1, totalPages, totalItems);
        drawTextRightPx(buf, kPickerW, kPickerH, kPickerW - 22, 17, pageBuf, 17,
                        accentGold, shadow);

        // 6 Category Filter Tabs (y = 60..92) using cached category counts!
        static const char* kCarCatZhS[6] = {"全部车辆", "痛车涂装", "国产小米", "GT与赛车", "超跑街车", "纯电 EV"};
        static const char* kCarCatZhT[6] = {"全部車輛", "痛車塗裝", "國產小米", "GT與賽車", "超跑街車", "純電 EV"};
        static const char* kCarCatEn[6]  = {"ALL CARS", "ITASHAS", "CHINA/MI", "RACE & GT", "STREET", "EV ONLY"};
        static const char* kCarCatJa[6]  = {"全車種", "痛車/塗装", "中国/小米", "GT/レース", "市販/超跑", "EV電気"};

        static const char* kTrkCatZhS[6] = {"全部 AC", "中国赛道", "纽北欧洲", "日系山路", "国际 F1", "原版(昼夜)"};
        static const char* kTrkCatZhT[6] = {"全部 AC", "中國賽道", "紐北歐洲", "日系山路", "國際 F1", "原版(晝夜)"};
        static const char* kTrkCatEn[6]  = {"ALL AC", "CHINA", "EU/NURB", "JP/TOUGE", "INTL F1", "STOCK RR3"};
        static const char* kTrkCatJa[6]  = {"全 AC", "中国コース", "欧州/ニュル", "日本/峠", "国際 F1", "標準(昼夜)"};

        if (!g_pickerCatCountsValid) {
            for (int ci = 0; ci < kPickerCatCount; ++ci) {
                g_pickerCatCounts[ci] = countPickerCategoryItems(g_ui.pickerMode, ci);
            }
            g_pickerCatCountsValid = true;
        }
        constexpr int kTabW = 182;
        constexpr int kTabGap = 7;
        for (int ci = 0; ci < kPickerCatCount; ++ci) {
            const int tx = 16 + ci * (kTabW + kTabGap);
            const bool selCat = (g_ui.pickerCat == ci);
            const char* cname = isCars
                ? loc4(lang, kCarCatZhS[ci], kCarCatZhT[ci], kCarCatEn[ci], kCarCatJa[ci])
                : loc4(lang, kTrkCatZhS[ci], kTrkCatZhT[ci], kTrkCatEn[ci], kTrkCatJa[ci]);
            const int cnt = g_pickerCatCounts[ci];
            char tabLbl[64]{};
            std::snprintf(tabLbl, sizeof(tabLbl), "%s (%d)", cname, cnt);

            const uint32_t tabFill = selCat
                ? (isCars ? rgbaPack(28, 92, 138, 250) : rgbaPack(24, 108, 72, 250))
                : rgbaPack(20, 27, 42, 232);
            fillRect(buf, kPickerW, kPickerH, tx, 60, kTabW, 32, tabFill);
            drawBorder(buf, kPickerW, kPickerH, tx, 60, kTabW, 32, selCat ? 2 : 1,
                       selCat ? accentGold : rgbaPack(68, 84, 114, 210));
            drawTextCenterPx(buf, kPickerW, kPickerH, tx + kTabW / 2, 68, tabLbl, 14,
                             selCat ? accentGold : textDim, shadow);
        }

        // 4 x 3 Card Grid base layer (unselected state — cached for instant cursor moves!)
        if (totalItems == 0) {
            drawTextCenterPx(
                buf, kPickerW, kPickerH, kPickerW / 2, 310,
                loc4(lang,
                     "当前分类或搜索条件下无匹配项 — 按 L/R 切换分类或按 X 修改筛选",
                     "目前分類或搜尋條件下無符合項目 — 按 L/R 切換分類或按 X 修改篩選",
                     "NO MATCHING ITEMS — PRESS L/R FOR CATEGORY OR X TO EDIT FILTER",
                     "該当項目なし — L/R でカテゴリ変更、X で検索条件を編集"),
                18, accentOrange, shadow);
        } else {
            const int pageStart = curPage * kPickerPerPage;
            const int pageEnd = std::min(totalItems, pageStart + kPickerPerPage);

            for (int idx = pageStart; idx < pageEnd; ++idx) {
                const int slot = idx - pageStart;
                const int row = slot / kPickerCols;
                const int col = slot % kPickerCols;
                const int cx = kGridX0 + col * (kCardW + kGapX);
                const int cy = kGridY0 + row * (kCardH + kGapY);
                const int tx = cx + 7;
                const int ty = cy + 6;
                const int itemVal = g_pickerItems[static_cast<size_t>(idx)];

                fillRect(buf, kPickerW, kPickerH, cx, cy, kCardW, kCardH,
                         rgbaPack(20, 27, 42, 240));

                bool isActive = false;
                char cardTitle[112]{};
                char leftBadge[36]{};
                uint32_t leftBadgeBg = rgbaPack(18, 148, 72, 232);
                char rightBadge[36]{};

                if (isCars) {
                    if (itemVal < 0) {
                        isActive = (actCarIdx < 0);
                        paintProceduralStockCarThumb(buf, kPickerW, kPickerH, tx, ty, lang);
                        std::snprintf(cardTitle, sizeof(cardTitle), "%s",
                                      loc4(lang, "原版车库车辆 (关闭MOD)",
                                           "原版車庫車輛 (關閉MOD)",
                                           "Stock RR3 Garage Car",
                                           "標準ガレージ車両 (MODオフ)"));
                        std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                      isActive ? loc4(lang, "使用中", "使用中", "ACTIVE", "使用中")
                                               : loc4(lang, "原版", "原版", "STOCK", "標準"));
                        if (!isActive) leftBadgeBg = rgbaPack(24, 106, 174, 224);
                        std::snprintf(rightBadge, sizeof(rightBadge), "RR3");
                    } else {
                        const InstalledModInfo* m = modManagerCarAt(itemVal);
                        isActive = (itemVal == actCarIdx);
                        if (m != nullptr) {
                            const char* locCarName =
                                localizedModCarName(m->id, m->name, static_cast<int>(lang));
                            const uint32_t* thumb = getCachedModThumb(m, false);
                            if (thumb != nullptr) {
                                blitThumb256x116(buf, kPickerW, kPickerH, tx, ty, thumb);
                            } else {
                                paintProceduralFallbackModThumb(buf, kPickerW, kPickerH, tx, ty,
                                                                locCarName, false);
                            }
                            std::snprintf(cardTitle, sizeof(cardTitle), "%s", locCarName);
                            if (isActive) {
                                std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                              loc4(lang, "使用中", "使用中", "ACTIVE", "使用中"));
                                leftBadgeBg = rgbaPack(18, 152, 74, 236);
                            } else if (m->isEv || m->gears == 1) {
                                std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                              m->gears == 2
                                                  ? loc4(lang, "纯电2档", "純電2檔", "EV 2SPD", "EV 2速")
                                                  : loc4(lang, "纯电", "純電", "EV", "EV"));
                                leftBadgeBg = rgbaPack(16, 128, 168, 228);
                            }
                            if (m->hasPhysics && m->bhp > 1.0f) {
                                std::snprintf(rightBadge, sizeof(rightBadge),
                                              loc4(lang, "%.0f 马力", "%.0f 馬力", "%.0f HP", "%.0f 馬力"),
                                              static_cast<double>(m->bhp));
                            } else if (m->drivetrain[0] != '\0') {
                                std::snprintf(rightBadge, sizeof(rightBadge), "%s",
                                              m->drivetrain);
                            }
                        }
                    }
                } else if (g_ui.pickerCat == 5) {
                    const TimeTrialTrackEntry* te = timeTrialTrackAt(itemVal);
                    if (te != nullptr) {
                        isActive = (actTrkIdx < 0 && te->trackId == curTrackId);
                        formatLocalizedStockTrackName(te->rawVenue, te->rawVariant, te->name,
                                                      static_cast<int>(lang), cardTitle, sizeof(cardTitle));
                        const uint32_t* thumb = getCachedStockTrackThumb(te, lang);
                        if (thumb != nullptr) {
                            blitThumb256x116(buf, kPickerW, kPickerH, tx, ty, thumb);
                        } else {
                            paintProceduralFallbackModThumb(buf, kPickerW, kPickerH, tx, ty,
                                                            cardTitle, true);
                        }
                        const int tod = detectTrackTod(te->name);
                        if (isActive) {
                            std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                          loc4(lang, "使用中", "使用中", "ACTIVE", "使用中"));
                            leftBadgeBg = rgbaPack(18, 152, 74, 236);
                        } else if (tod == 3) {
                            std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                          loc4(lang, "夜间", "夜間", "NIGHT", "夜間"));
                            leftBadgeBg = rgbaPack(58, 52, 148, 228);
                        } else if (tod == 2) {
                            std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                          loc4(lang, "黄昏", "黃昏", "EVE", "夕方"));
                            leftBadgeBg = rgbaPack(188, 86, 36, 228);
                        } else if (tod == 1) {
                            std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                          loc4(lang, "清晨", "清晨", "MORN", "早朝"));
                            leftBadgeBg = rgbaPack(168, 118, 34, 228);
                        } else if (tod == 4) {
                            std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                          loc4(lang, "阴天", "陰天", "CLOUD", "曇天"));
                            leftBadgeBg = rgbaPack(92, 106, 126, 226);
                        } else if (tod == 5) {
                            std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                          loc4(lang, "午后", "午後", "PM", "午後"));
                            leftBadgeBg = rgbaPack(36, 126, 168, 224);
                        } else {
                            std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                          loc4(lang, "白天", "白天", "DAY", "昼間"));
                            leftBadgeBg = rgbaPack(28, 116, 184, 224);
                        }
                        const StockTrackLayoutData* lay =
                            findStockTrackLayout(te->rawVenue, te->rawVariant, te->name);
                        if (lay != nullptr && lay->lengthMeters >= 400) {
                            std::snprintf(rightBadge, sizeof(rightBadge), "%.1f km",
                                          static_cast<double>(lay->lengthMeters) / 1000.0);
                        } else {
                            std::snprintf(rightBadge, sizeof(rightBadge), "#%d", te->trackId);
                        }
                    }
                } else {
                    const InstalledModInfo* m = modManagerTrackAt(itemVal);
                    isActive = (itemVal == actTrkIdx);
                    if (m != nullptr) {
                        const char* locTrkName =
                            localizedModTrackName(m->id, m->name, static_cast<int>(lang));
                        const uint32_t* thumb = getCachedModThumb(m, true);
                        if (thumb != nullptr) {
                            blitThumb256x116(buf, kPickerW, kPickerH, tx, ty, thumb);
                        } else {
                            paintProceduralFallbackModThumb(buf, kPickerW, kPickerH, tx, ty,
                                                            locTrkName, true);
                        }
                        std::snprintf(cardTitle, sizeof(cardTitle), "%s", locTrkName);
                        if (isActive) {
                            std::snprintf(leftBadge, sizeof(leftBadge), "%s",
                                          loc4(lang, "使用中", "使用中", "ACTIVE", "使用中"));
                            leftBadgeBg = rgbaPack(18, 152, 74, 236);
                        }
                        if (m->lengthMeters >= 500) {
                            std::snprintf(rightBadge, sizeof(rightBadge), "%.1f km",
                                          static_cast<double>(m->lengthMeters) / 1000.0);
                        } else if (m->donorTrackId >= 0) {
                            std::snprintf(rightBadge, sizeof(rightBadge), "#%d", m->donorTrackId);
                        }
                    }
                }

                drawBorder(buf, kPickerW, kPickerH, tx, ty, kPickerThumbW, kPickerThumbH, 1,
                           rgbaPack(58, 72, 100, 190));

                if (leftBadge[0] != '\0') {
                    const int bw = measureTextPx(leftBadge, 12) + 12;
                    fillRectBlend(buf, kPickerW, kPickerH, tx + 5, ty + 5, bw, 19, leftBadgeBg);
                    drawTextPx(buf, kPickerW, kPickerH, tx + 11, ty + 8, leftBadge, 12,
                               textWhite, shadow);
                }
                if (rightBadge[0] != '\0') {
                    const int rw = measureTextPx(rightBadge, 12) + 12;
                    const int rx = tx + kPickerThumbW - rw - 5;
                    fillRectBlend(buf, kPickerW, kPickerH, rx, ty + 5, rw, 19,
                                  rgbaPack(10, 14, 24, 206));
                    drawTextPx(buf, kPickerW, kPickerH, rx + 6, ty + 8, rightBadge, 12,
                               accentGold, shadow);
                }

                drawTextClippedPx(buf, kPickerW, kPickerH, cx + 9, cy + 128, cardTitle,
                                  14, kCardW - 18,
                                  isActive ? accentGreen : textWhite, shadow);

                if (isActive) {
                    drawBorder(buf, kPickerW, kPickerH, cx, cy, kCardW, kCardH, 2, accentGreen);
                } else {
                    drawBorder(buf, kPickerW, kPickerH, cx, cy, kCardW, kCardH, 1,
                               rgbaPack(56, 70, 98, 210));
                }
            }
        }

        // Snapshot complete static base layer (before cursor highlight & detail bar!)
        if (!g_pickerHasPendingThumbs) {
            g_pickerPageCache.pixels = g_canvas;
            g_pickerPageCache.valid = true;
            g_pickerPageCache.thumbsComplete = true;
            g_pickerPageCache.mode = g_ui.pickerMode;
            g_pickerPageCache.cat = g_ui.pickerCat;
            g_pickerPageCache.page = curPage;
            g_pickerPageCache.lang = static_cast<int>(lang);
            g_pickerPageCache.actCar = actCarIdx;
            g_pickerPageCache.actTrk = actTrkIdx;
            g_pickerPageCache.curTrackId = curTrackId;
            std::snprintf(g_pickerPageCache.search, sizeof(g_pickerPageCache.search),
                          "%s", g_ui.pickerSearch);
        }
    }

    // Paint ONLY the active cursor card highlight over the base layer (zero full-page redraw!)
    if (totalItems > 0 && g_ui.pickerCursor >= 0 && g_ui.pickerCursor < totalItems) {
        const int pageStart = curPage * kPickerPerPage;
        const int slot = g_ui.pickerCursor - pageStart;
        if (slot >= 0 && slot < kPickerPerPage) {
            const int row = slot / kPickerCols;
            const int col = slot % kPickerCols;
            const int cx = kGridX0 + col * (kCardW + kGapX);
            const int cy = kGridY0 + row * (kCardH + kGapY);
            const int tx = cx + 7;
            const int ty = cy + 6;
            const int itemVal = g_pickerItems[static_cast<size_t>(g_ui.pickerCursor)];

            // Subtle gold highlight tint in title bar strip + gold borders
            fillRect(buf, kPickerW, kPickerH, cx + 3, cy + 123, kCardW - 6, kCardH - 126,
                     rgbaPack(32, 58, 102, 252));
            char selTitle[112]{};
            if (isCars) {
                if (itemVal < 0) {
                    std::snprintf(selTitle, sizeof(selTitle), "%s",
                                  loc4(lang, "原版车库车辆 (关闭MOD)",
                                       "原版車庫車輛 (關閉MOD)",
                                       "Stock RR3 Garage Car",
                                       "標準ガレージ車両 (MODオフ)"));
                } else if (const InstalledModInfo* m = modManagerCarAt(itemVal)) {
                    std::snprintf(selTitle, sizeof(selTitle), "%s",
                                  localizedModCarName(m->id, m->name, static_cast<int>(lang)));
                }
            } else if (g_ui.pickerCat == 5) {
                if (const TimeTrialTrackEntry* te = timeTrialTrackAt(itemVal)) {
                    formatLocalizedStockTrackName(te->rawVenue, te->rawVariant, te->name,
                                                  static_cast<int>(lang), selTitle, sizeof(selTitle));
                }
            } else if (const InstalledModInfo* m = modManagerTrackAt(itemVal)) {
                std::snprintf(selTitle, sizeof(selTitle), "%s",
                              localizedModTrackName(m->id, m->name, static_cast<int>(lang)));
            }
            drawTextClippedPx(buf, kPickerW, kPickerH, cx + 9, cy + 128, selTitle,
                              14, kCardW - 18, accentGold, shadow);
            drawBorder(buf, kPickerW, kPickerH, tx, ty, kPickerThumbW, kPickerThumbH, 1,
                       rgbaPack(255, 224, 118, 220));
            drawBorder(buf, kPickerW, kPickerH, cx, cy, kCardW, kCardH, 3, accentGold);
            fillRect(buf, kPickerW, kPickerH, cx + 3, cy + 3, kCardW - 6, 3, accentGold);
        }
    }

    // Bottom detail & controls bar (y = 597..657)
    fillRect(buf, kPickerW, kPickerH, 3, 597, kPickerW - 6, 1,
             rgbaPack(78, 98, 134, 220));
    fillRect(buf, kPickerW, kPickerH, 3, 598, kPickerW - 6, 59,
             rgbaPack(15, 22, 36, 250));

    // Line 1: Full untruncated metadata of the currently selected card
    char detailBuf[256]{};
    if (totalItems > 0 && g_ui.pickerCursor >= 0 && g_ui.pickerCursor < totalItems) {
        const int itemVal = g_pickerItems[static_cast<size_t>(g_ui.pickerCursor)];
        if (isCars) {
            if (itemVal < 0) {
                std::snprintf(detailBuf, sizeof(detailBuf), "%s",
                              loc4(lang,
                                   "当前选中: 原版车库车辆 (关闭 AC 车辆覆盖，使用 RR3 原版车库当前车辆)",
                                   "目前選中: 原版車庫車輛 (關閉 AC 車輛覆蓋，使用 RR3 原版車庫目前車輛)",
                                   "SELECTED: Stock RR3 Garage Car (disables AC car override)",
                                   "選択中: 標準ガレージ車両 (AC車両MODを無効化)"));
            } else if (const InstalledModInfo* m = modManagerCarAt(itemVal)) {
                const char* locCarName =
                    localizedModCarName(m->id, m->name, static_cast<int>(lang));
                const char* locBrand =
                    localizedModCarBrand(m->id, m->brand, static_cast<int>(lang));
                char gearStr[32]{};
                if (m->isEv || m->gears == 1) {
                    std::snprintf(gearStr, sizeof(gearStr), "%s",
                                  m->gears == 2
                                      ? loc4(lang, "纯电2速", "純電2速", "EV 2-Speed", "EV 2速")
                                      : loc4(lang, "纯电单速", "純電單速", "EV 1-Speed", "EV 1速"));
                } else if (m->gears > 1) {
                    std::snprintf(gearStr, sizeof(gearStr),
                                  loc4(lang, "%d速", "%d速", "%d-Speed", "%d速"), m->gears);
                }
                if (m->hasPhysics && m->bhp > 1.0f) {
                    std::snprintf(detailBuf, sizeof(detailBuf),
                                  loc4(lang,
                                       "%s%s%s  ·  %.0f 马力  ·  %.0f km/h%s%s%s%s",
                                       "%s%s%s  ·  %.0f 馬力  ·  %.0f km/h%s%s%s%s",
                                       "%s%s%s  ·  %.0f HP  ·  %.0f km/h%s%s%s%s",
                                       "%s%s%s  ·  %.0f 馬力  ·  %.0f km/h%s%s%s%s"),
                                  locBrand[0] ? locBrand : "",
                                  locBrand[0] ? "  |  " : "",
                                  locCarName,
                                  static_cast<double>(m->bhp),
                                  static_cast<double>(m->topSpeedKmh),
                                  m->drivetrain[0] ? "  ·  " : "",
                                  m->drivetrain,
                                  gearStr[0] ? "  ·  " : "",
                                  gearStr);
                } else {
                    std::snprintf(detailBuf, sizeof(detailBuf), "%s  ·  ID: %s",
                                  locCarName, m->id);
                }
            }
        } else if (g_ui.pickerCat == 5) {
            if (const TimeTrialTrackEntry* te = timeTrialTrackAt(itemVal)) {
                char locName[112]{};
                formatLocalizedStockTrackName(te->rawVenue, te->rawVariant, te->name,
                                              static_cast<int>(lang), locName, sizeof(locName));
                const StockTrackLayoutData* lay =
                    findStockTrackLayout(te->rawVenue, te->rawVariant, te->name);
                if (lay != nullptr && lay->lengthMeters >= 400) {
                    std::snprintf(detailBuf, sizeof(detailBuf),
                                  loc4(lang,
                                       "原版赛道 [#%d] %s  ·  %.2f km  ·  %s",
                                       "原版賽道 [#%d] %s  ·  %.2f km  ·  %s",
                                       "STOCK RR3 [#%d] %s  ·  %.2f km  ·  %s",
                                       "標準 RR3 [#%d] %s  ·  %.2f km  ·  %s"),
                                  te->trackId, locName,
                                  static_cast<double>(lay->lengthMeters) / 1000.0, te->name);
                } else {
                    std::snprintf(detailBuf, sizeof(detailBuf),
                                  loc4(lang,
                                       "原版官方赛道 [#%d] %s  ·  %s",
                                       "原版官方賽道 [#%d] %s  ·  %s",
                                       "STOCK RR3 TRACK [#%d] %s  ·  %s",
                                       "標準 RR3 コース [#%d] %s  ·  %s"),
                                  te->trackId, locName, te->name);
                }
            }
        } else if (const InstalledModInfo* m = modManagerTrackAt(itemVal)) {
            const char* locTrkName =
                localizedModTrackName(m->id, m->name, static_cast<int>(lang));
            if (m->lengthMeters >= 100) {
                std::snprintf(detailBuf, sizeof(detailBuf),
                              "%s  ·  %.2f km  ·  %s (#%d)",
                              locTrkName, static_cast<double>(m->lengthMeters) / 1000.0,
                              m->id, m->donorTrackId);
            } else {
                std::snprintf(detailBuf, sizeof(detailBuf),
                              "%s  ·  %s (#%d)", locTrkName, m->id, m->donorTrackId);
            }
        }
    }
    if (detailBuf[0] != '\0') {
        drawTextClippedPx(buf, kPickerW, kPickerH, 20, 604, detailBuf, 15,
                          kPickerW - 40, accentGold, shadow);
    }

    // Line 2: Controller Legend
    drawTextPx(
        buf, kPickerW, kPickerH, 20, 631,
        loc4(lang,
             "十字键/摇杆:选卡    L/R:切换分类    ZL/ZR:极速翻页    X:关键词搜索    A:装备并返回    Y:装备并立即发车    B:返回",
             "十字鍵/搖桿:選卡    L/R:切換分類    ZL/ZR:極速翻頁    X:關鍵字搜尋    A:裝備並返回    Y:裝備並立即發車    B:返回",
             "D-PAD/STICK:Select   L/R:Category   ZL/ZR:Page   X:Search   A:Equip   Y:Equip & Race   B:Back",
             "十字/スティック:選択   L/R:分類   ZL/ZR:ページ   X:検索   A:装備   Y:装備して開始   B:戻る"),
        13, textDim, shadow);
}

// ---------------------------------------------------------------------------
// Localized display helpers (Simplified Chinese / Traditional Chinese / English / Japanese)
// ---------------------------------------------------------------------------
const char* weatherModeLabel(platform::WeatherMode mode,
                             platform::OverlayLanguage lang) {
    switch (mode) {
        case platform::WeatherMode::Clear:
            return loc4(lang, "晴空正午", "晴空正午", "CLEAR NOON", "快晴");
        case platform::WeatherMode::Sunset:
            return loc4(lang, "夕阳晚霞", "夕陽晚霞", "SUNSET GLOW", "夕焼け・夕暮れ");
        case platform::WeatherMode::Windy:
            return loc4(lang, "刮风阴天", "颳風陰天", "WINDY OVERCAST", "強風・曇り");
        case platform::WeatherMode::Rain:
            return loc4(lang, "降雨湿滑", "降雨濕滑", "RAIN (WET GRIP)", "雨 (ウェット)");
        case platform::WeatherMode::Thunderstorm:
            return loc4(lang, "雷暴雨闪电", "雷暴雨閃電", "THUNDERSTORM", "雷雨・稲妻");
        case platform::WeatherMode::Cycle:
            return loc4(lang, "动态天气轮换", "動態天氣輪換", "DYNAMIC CYCLE", "動的サイクル");
        case platform::WeatherMode::Auto:
        default:
            return loc4(lang, "关闭 (赛道默认)", "關閉 (賽道預設)", "OFF (TRACK STD)", "オフ (標準)");
    }
}

const char* rumbleLabel(platform::RumbleLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::rumbleLevelDisplayName(lvl);
    switch (lvl) {
        case platform::RumbleLevel::Off: return loc4(lang, "关闭", "關閉", "OFF", "オフ");
        case platform::RumbleLevel::Low: return loc4(lang, "弱", "弱", "LOW", "弱");
        case platform::RumbleLevel::High: return loc4(lang, "强", "強", "HIGH", "強");
        case platform::RumbleLevel::Medium:
        default: return loc4(lang, "中", "中", "MEDIUM", "中");
    }
}

const char* resModeLabel(platform::ResolutionMode mode, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::resolutionModeDisplayName(mode);
    switch (mode) {
        case platform::ResolutionMode::Res720p:
            return loc4(lang, "锁定 720P", "鎖定 720P", "720P", "720P 固定");
        case platform::ResolutionMode::Res1080p:
            return loc4(lang, "强制 1080P", "強制 1080P", "1080P", "1080P 強制");
        case platform::ResolutionMode::Auto:
        default:
            return loc4(lang, "自动 (底座1080P)", "自動 (底座1080P)", "AUTO", "自動 (TV 1080P)");
    }
}

const char* graphicsLabel(platform::GraphicsPreset p, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::graphicsPresetDisplayName(p);
    switch (p) {
        case platform::GraphicsPreset::Default:
            return loc4(lang, "原版默认", "原版預設", "DEFAULT", "標準デフォルト");
        case platform::GraphicsPreset::IosPro:
            return loc4(lang, "iOS Pro 画质", "iOS Pro 畫質", "IOS PRO", "iOS Pro 画質");
        case platform::GraphicsPreset::UltraExp:
            return loc4(lang, "终极画质+ (实验)", "終極畫質+ (實驗)", "ULTRA+ (EXP)", "ウルトラ+ (実験)");
        case platform::GraphicsPreset::SwitchUltra:
        default:
            return loc4(lang, "Switch 极致画质", "Switch 極致畫質", "SWITCH ULTRA", "Switch ウルトラ");
    }
}

const char* casLabel(platform::CasSharpenLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::casSharpenDisplayName(lvl);
    switch (lvl) {
        case platform::CasSharpenLevel::Off: return loc4(lang, "关闭", "關閉", "OFF", "オフ");
        case platform::CasSharpenLevel::High: return loc4(lang, "高 (CAS)", "高 (CAS)", "HIGH", "強 (CAS)");
        case platform::CasSharpenLevel::Low:
        default: return loc4(lang, "低 (CAS)", "低 (CAS)", "LOW", "弱 (CAS)");
    }
}

const char* smokeLabel(platform::SmokeLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::smokeLevelDisplayName(lvl);
    switch (lvl) {
        case platform::SmokeLevel::Original: return loc4(lang, "原版", "原版", "STOCK", "標準");
        case platform::SmokeLevel::Thick: return loc4(lang, "浓烟", "濃煙", "THICK", "濃煙");
        case platform::SmokeLevel::DriftMax: return loc4(lang, "狂暴漂移", "狂暴甩尾", "DRIFT MAX", "最大ドリフト");
        case platform::SmokeLevel::Enhanced:
        default: return loc4(lang, "增强", "增強", "ENHANCED", "強化");
    }
}

const char* nextStyleLabel(platform::NextLookStyle st, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::nextLookStyleDisplayName(st);
    switch (st) {
        case platform::NextLookStyle::Off: return loc4(lang, "原版色彩", "原版色彩", "OFF", "標準カラー");
        case platform::NextLookStyle::Cinema: return loc4(lang, "电影大片", "電影大片", "CINEMA", "シネマ");
        case platform::NextLookStyle::Vivid: return loc4(lang, "鲜艳竞技", "鮮豔競技", "VIVID", "ビビッド");
        case platform::NextLookStyle::Next:
        default: return loc4(lang, "Next 写实", "Next 寫實", "NEXT", "Next リアル");
    }
}

const char* acesLabel(platform::AcesToneMapLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::acesToneMapDisplayName(lvl);
    switch (lvl) {
        case platform::AcesToneMapLevel::Off: return loc4(lang, "关闭", "關閉", "OFF", "オフ");
        case platform::AcesToneMapLevel::Strong: return loc4(lang, "浓烈 (ACES)", "濃烈 (ACES)", "STRONG", "強 (ACES)");
        case platform::AcesToneMapLevel::Standard:
        default: return loc4(lang, "标准 (ACES)", "標準 (ACES)", "STANDARD", "標準 (ACES)");
    }
}

const char* bloomLabel(platform::BloomLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::bloomLevelDisplayName(lvl);
    switch (lvl) {
        case platform::BloomLevel::Off: return loc4(lang, "关闭", "關閉", "OFF", "オフ");
        case platform::BloomLevel::Soft: return loc4(lang, "柔和", "柔和", "SOFT", "ソフト");
        case platform::BloomLevel::Strong: return loc4(lang, "强烈", "強烈", "STRONG", "強");
        case platform::BloomLevel::Cinema:
        default: return loc4(lang, "电影", "電影", "CINEMA", "シネマ");
    }
}

const char* clearcoatLabel(platform::ClearcoatLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::clearcoatLevelDisplayName(lvl);
    switch (lvl) {
        case platform::ClearcoatLevel::Off: return loc4(lang, "原版漆面", "原版漆面", "OFF", "標準塗装");
        case platform::ClearcoatLevel::Mirror: return loc4(lang, "镜面釉彩", "鏡面釉彩", "MIRROR", "鏡面グロス");
        case platform::ClearcoatLevel::Enhanced:
        default: return loc4(lang, "清漆增强", "清漆增強", "ENHANCED", "クリア強化");
    }
}

const char* trackSurfaceLabel(platform::TrackSurfaceMode mode, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::trackSurfaceDisplayName(mode);
    switch (mode) {
        case platform::TrackSurfaceMode::Dry: return loc4(lang, "干燥写实", "乾燥寫實", "DRY", "ドライ");
        case platform::TrackSurfaceMode::Wet: return loc4(lang, "雨后镜面", "雨後鏡面", "WET", "ウェット鏡面");
        case platform::TrackSurfaceMode::Damp:
        default: return loc4(lang, "微湿光泽", "微濕光澤", "DAMP", "微湿ツヤ");
    }
}

const char* fakeGiLabel(platform::FakeGiLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::fakeGiLevelDisplayName(lvl);
    switch (lvl) {
        case platform::FakeGiLevel::Off: return loc4(lang, "关闭", "關閉", "OFF", "オフ");
        case platform::FakeGiLevel::Sky: return loc4(lang, "冷蓝天光", "冷藍天光", "SKY", "スカイ青");
        case platform::FakeGiLevel::Natural:
        default: return loc4(lang, "自然补光", "自然補光", "NATURAL", "ナチュラル");
    }
}

const char* metalPbrLabel(platform::MetalPbrLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::metalPbrLevelDisplayName(lvl);
    switch (lvl) {
        case platform::MetalPbrLevel::Off: return loc4(lang, "原版塑料", "原版塑膠", "OFF", "標準");
        case platform::MetalPbrLevel::Chrome: return loc4(lang, "拉丝铬钢", "拉絲鉻鋼", "CHROME", "クローム");
        case platform::MetalPbrLevel::Realism:
        default: return loc4(lang, "写实金属", "寫實金屬", "REALISM", "リアル金属");
    }
}

const char* ssaoLabel(platform::SsaoLevel lvl, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::ssaoLevelDisplayName(lvl);
    switch (lvl) {
        case platform::SsaoLevel::Off: return loc4(lang, "关闭", "關閉", "OFF", "オフ");
        case platform::SsaoLevel::Strong: return loc4(lang, "强力接地", "強力接地", "STRONG", "強 (濃陰影)");
        case platform::SsaoLevel::Standard:
        default: return loc4(lang, "标准 (推荐)", "標準 (推薦)", "STANDARD", "標準 (推奨)");
    }
}

const char* ssrLabel(platform::SsrMode mode, platform::OverlayLanguage lang) {
    if (lang == platform::OverlayLanguage::En) return platform::ssrModeDisplayName(mode);
    switch (mode) {
        case platform::SsrMode::Off: return loc4(lang, "关闭", "關閉", "OFF", "オフ");
        case platform::SsrMode::Always: return loc4(lang, "常开 (底座推荐)", "常開 (底座推薦)", "ALWAYS", "常時 (TV推奨)");
        case platform::SsrMode::WetOnly:
        default: return loc4(lang, "仅雨湿路面", "僅雨濕路面", "WET ONLY", "ウェット時のみ");
    }
}

const char* chaseCamLabel(platform::ChaseCamStyle style, platform::OverlayLanguage lang) {
    switch (style) {
        case platform::ChaseCamStyle::Nfs19Dynamic:
            return loc4(lang, "极品飞车19 动态甩尾", "極品飛車19 動態甩尾",
                        "NFS 2015 DYNAMIC DRIFT", "NFS 2015 ダイナミック");
        case platform::ChaseCamStyle::Nfs19LowWide:
            return loc4(lang, "极品飞车19 低趴广角", "極品飛車19 低趴廣角",
                        "NFS 2015 LOW & WIDE", "NFS 2015 ロー&ワイド");
        case platform::ChaseCamStyle::Stock:
        default:
            return loc4(lang, "原版默认", "原版預設", "STOCK", "標準");
    }
}

const char* driftPhysicsLabel(platform::DriftPhysicsMode mode, platform::OverlayLanguage lang) {
    switch (mode) {
        case platform::DriftPhysicsMode::StreetDrift:
            return loc4(lang, "街头可控漂移", "街頭可控甩尾",
                        "SPORT SLIDE (STREET)", "スポーツスライド");
        case platform::DriftPhysicsMode::ProDrift:
            return loc4(lang, "专业后驱甩尾", "專業後驅甩尾",
                        "PRO RWD DRIFT", "プロ FR ドリフト");
        case platform::DriftPhysicsMode::RallyLoose:
            return loc4(lang, "拉力松散漂移 (砂石)", "拉力鬆散甩尾 (砂石)",
                        "RALLY LOOSE (GRAVEL)", "ラリーダート (グラベル)");
        case platform::DriftPhysicsMode::Stock:
        default:
            return loc4(lang, "原版物理 (含路面抓地)", "原版物理 (含路面抓地)",
                        "STOCK (+ SURFACE GRIP)", "標準物理 (路面グリップ)");
    }
}

const char* wiperModeLabel(platform::WiperMode mode, platform::OverlayLanguage lang) {
    switch (mode) {
        case platform::WiperMode::Fast:
            return loc4(lang, "高速刮拭", "高速刮拭", "FAST SWEEP", "高速ワイパー");
        case platform::WiperMode::Off:
            return loc4(lang, "关闭 (纯水流)", "關閉 (純水流)", "OFF (BEADS ONLY)", "オフ (雨粒のみ)");
        case platform::WiperMode::Auto:
        default:
            return loc4(lang, "自动感应 (推荐)", "自動感應 (推薦)", "AUTO (RAIN)", "オート (自動)");
    }
}

const char* customRaceModeShortLabel(int mode, platform::OverlayLanguage lang) {
    switch (mode) {
        case 0: return loc4(lang, "热圈计时", "熱圈計時", "HOTLAP TT", "ホットラップ");
        case 1: return loc4(lang, "单圈计时", "單圈計時", "1-LAP TT", "1周TT");
        case 2: return loc4(lang, "自定义杯赛", "自訂盃賽", "CUP RACE", "カップ戦");
        case 3: return loc4(lang, "淘汰赛", "淘汰賽", "ELIMINATION", "エリミネーション");
        case 4: return loc4(lang, "单独对决", "單獨對決", "HEAD-TO-HEAD", "1対1対決");
        case 5: return loc4(lang, "耐力赛", "耐力賽", "ENDURANCE", "エンデュランス");
        case 6: return loc4(lang, "速度纪录", "速度紀錄", "SPEED RECORD", "スピード記録");
        case 7: return loc4(lang, "越野赛", "越野賽", "AUTOCROSS", "オートクロス");
        case 8: return loc4(lang, "极速快照", "極速快照", "SPEED SNAP", "スピードスナップ");
        case 9: return loc4(lang, "追逐赛", "追逐賽", "HUNTER", "ハンター");
        case 10: return loc4(lang, "沙盒自由跑", "沙盒自由跑", "SANDBOX", "サンドボックス");
        default: return loc4(lang, "杯赛", "盃賽", "CUP", "カップ戦");
    }
}

const char* customRaceModeLabel(int mode, platform::OverlayLanguage lang) {
    switch (mode) {
        case 0: return loc4(lang, "热圈计时 (无限圈 · 0 AI)", "熱圈計時 (無限圈 · 0 AI)", "HOTLAP TIME TRIAL (0 AI)", "ホットラップ (0 AI)");
        case 1: return loc4(lang, "单圈计时 (1-Lap TT)", "單圈計時 (1-Lap TT)", "1-LAP TIME TRIAL", "1周タイムトライアル");
        case 2: return loc4(lang, "杯赛 (Cup · 完整发车位)", "盃賽 (Cup · 完整起跑位)", "CUP RACE (FULL GRID)", "カップ戦 (グリッド対応)");
        case 3: return loc4(lang, "淘汰赛 (Elimination)", "淘汰賽 (Elimination)", "ELIMINATION", "エリミネーション");
        case 4: return loc4(lang, "单独对决 (Head-to-Head)", "單獨對決 (Head-to-Head)", "HEAD-TO-HEAD (1v1)", "1対1 対決 (H2H)");
        case 5: return loc4(lang, "耐力赛 (Endurance)", "耐力賽 (Endurance)", "ENDURANCE", "エンデュランス");
        case 6: return loc4(lang, "速度纪录 (Speed Record)", "速度紀錄 (Speed Record)", "SPEED RECORD", "スピードレコード");
        case 7: return loc4(lang, "越野赛 (Autocross)", "越野賽 (Autocross)", "AUTOCROSS", "オートクロス");
        case 8: return loc4(lang, "极速快照 (Speed Snap)", "極速快照 (Speed Snap)", "SPEED SNAP", "スピードスナップ");
        case 9: return loc4(lang, "追逐赛 (Hunter)", "追逐賽 (Hunter)", "HUNTER", "ハンター");
        case 10: return loc4(lang, "沙盒自由跑 (Sandbox)", "沙盒自由跑 (Sandbox)", "SANDBOX FREE RUN", "サンドボックス");
        default: return loc4(lang, "杯赛 (Cup)", "盃賽 (Cup)", "CUP RACE", "カップ戦");
    }
}

const char* customOpponentPresetLabel(int preset, const char* customIds,
                                      platform::OverlayLanguage lang,
                                      char* outBuf, size_t outSize) {
    switch (preset) {
        case 1:
            std::snprintf(outBuf, outSize, "%s",
                          loc4(lang, "同车型统一赛 (One-Make)", "同車型統一賽 (One-Make)",
                               "ONE-MAKE (SAME CAR)", "ワンメイク (同車種)"));
            break;
        case 2:
            std::snprintf(outBuf, outSize, "%s",
                          loc4(lang, "GT3 / 超跑混战", "GT3 / 超跑混戰",
                               "GT3 & SUPERCARS", "GT3 / スーパーカー"));
            break;
        case 3:
            std::snprintf(outBuf, outSize, "%s",
                          loc4(lang, "旗舰超跑 / LMP 混战", "旗艦超跑 / LMP 混戰",
                               "HYPERCARS & LMP", "ハイパーカー / LMP"));
            break;
        case 4:
            std::snprintf(outBuf, outSize, "%s: %.22s",
                          loc4(lang, "自定义ID (A编辑)", "自訂ID (A編輯)", "IDS (A:EDIT)", "指定ID (A編集)"),
                          (customIds != nullptr && customIds[0] != '\0') ? customIds : "609,155,156,6,2");
            break;
        case 0:
        default:
            std::snprintf(outBuf, outSize, "%s",
                          loc4(lang, "同级别自动匹配", "同級別自動配對",
                               "AUTO CLASS", "クラス自動選出"));
            break;
    }
    return outBuf;
}

platform::SwitchBindButton& keyFieldForRow(platform::SwitchSettings& s, int row) {
    switch (row) {
        case kControlsKeyRowFirst + 0: return s.keyThrottle;
        case kControlsKeyRowFirst + 1: return s.keyBrake;
        case kControlsKeyRowFirst + 2: return s.keyUpshift;
        case kControlsKeyRowFirst + 3: return s.keyDownshift;
        case kControlsKeyRowFirst + 4: return s.keyCamera;
        case kControlsKeyRowFirst + 5: return s.keyRearView;
        case kControlsKeyRowFirst + 6:
        default: return s.keyPause;
    }
}

platform::SwitchBindButton captureButtonFromMask(uint64_t pressed) {
    using platform::SwitchBindButton;
    if ((pressed & HidNpadButton_ZR) != 0) return SwitchBindButton::ZR;
    if ((pressed & HidNpadButton_ZL) != 0) return SwitchBindButton::ZL;
    if ((pressed & HidNpadButton_R) != 0) return SwitchBindButton::R;
    if ((pressed & HidNpadButton_L) != 0) return SwitchBindButton::L;
    if ((pressed & HidNpadButton_AnySR) != 0) return SwitchBindButton::SR;
    if ((pressed & HidNpadButton_AnySL) != 0) return SwitchBindButton::SL;
    if ((pressed & HidNpadButton_A) != 0) return SwitchBindButton::A;
    if ((pressed & HidNpadButton_B) != 0) return SwitchBindButton::B;
    if ((pressed & HidNpadButton_X) != 0) return SwitchBindButton::X;
    if ((pressed & HidNpadButton_Y) != 0) return SwitchBindButton::Y;
    if ((pressed & HidNpadButton_Up) != 0) return SwitchBindButton::DpadUp;
    if ((pressed & HidNpadButton_Down) != 0) return SwitchBindButton::DpadDown;
    if ((pressed & HidNpadButton_Left) != 0) return SwitchBindButton::DpadLeft;
    if ((pressed & HidNpadButton_Right) != 0) return SwitchBindButton::DpadRight;
    if ((pressed & HidNpadButton_StickL) != 0) return SwitchBindButton::L3;
    if ((pressed & HidNpadButton_StickR) != 0) return SwitchBindButton::R3;
    if ((pressed & HidNpadButton_Plus) != 0) return SwitchBindButton::Plus;
    return SwitchBindButton::None;
}

void paintFullPanel() {
    const platform::SwitchSettings& s = switchPlatformSettings();
    const platform::OverlayLanguage lang = currentOverlayLang(s);
    g_renderLang = lang;

    g_canvas.assign(static_cast<size_t>(kPanelW) * kPanelH,
                    rgbaPack(12, 16, 26, 240));
    uint32_t* buf = g_canvas.data();
    const uint32_t shadow = rgbaPack(0, 0, 0, 195);
    const uint32_t borderCol = rgbaPack(240, 185, 50, 255);
    const uint32_t headerBg = rgbaPack(22, 32, 52, 250);
    const uint32_t accentGold = rgbaPack(255, 208, 64, 255);
    const uint32_t accentCyan = rgbaPack(96, 215, 255, 255);
    const uint32_t accentGreen = rgbaPack(92, 232, 130, 255);
    const uint32_t accentOrange = rgbaPack(255, 168, 76, 255);
    const uint32_t accentViolet = rgbaPack(215, 138, 255, 255);
    const uint32_t accentRed = rgbaPack(255, 110, 110, 255);
    const uint32_t textWhite = rgbaPack(244, 247, 255, 255);
    const uint32_t textDim = rgbaPack(165, 180, 205, 255);
    const uint32_t rowBg = rgbaPack(22, 29, 44, 236);
    const uint32_t rowSelBg = rgbaPack(36, 86, 156, 246);

    drawBorder(buf, kPanelW, kPanelH, 0, 0, kPanelW, kPanelH, 3, borderCol);
    fillRect(buf, kPanelW, kPanelH, 3, 3, kPanelW - 6, 52, headerBg);
    fillRect(buf, kPanelW, kPanelH, 3, 55, kPanelW - 6, 2, borderCol);

    // Header 6 tabs: Money | Switch | Controls | Next GFX | Race & Mods | GBA Save Slots
    const bool tabCur = (g_ui.activeTab == 0);
    const bool tabSw = (g_ui.activeTab == 1);
    const bool tabCtl = (g_ui.activeTab == 2);
    const bool tabNext = (g_ui.activeTab == 3);
    const bool tabTt = (g_ui.activeTab == 4);
    const bool tabSaves = (g_ui.activeTab == 5);

    auto drawTab = [&](int x, int w, bool active, uint32_t activeCol,
                       uint32_t activeFill, const char* title) {
        fillRect(buf, kPanelW, kPanelH, x, 10, w, 36,
                 active ? activeFill : rgbaPack(18, 26, 42, 224));
        drawBorder(buf, kPanelW, kPanelH, x, 10, w, 36, active ? 2 : 1,
                   active ? activeCol : textDim);
        drawTextCenterPx(buf, kPanelW, kPanelH, x + w / 2, 20, title, 13,
                         active ? activeCol : textDim, shadow);
    };

    drawTab(12, 116, tabCur, accentGold, rgbaPack(48, 86, 152, 250),
            loc4(lang, "1:货币修改", "1:貨幣修改", "1:MONEY", "1:通貨"));
    drawTab(132, 116, tabSw, accentCyan, rgbaPack(28, 96, 128, 250),
            loc4(lang, "2:系统画质", "2:系統畫質", "2:SWITCH", "2:システム"));
    drawTab(252, 116, tabCtl, accentOrange, rgbaPack(122, 68, 28, 250),
            loc4(lang, "3:驾驶改键", "3:駕駛改鍵", "3:CONTROLS", "3:操作設定"));
    drawTab(372, 116, tabNext, accentViolet, rgbaPack(96, 42, 134, 250),
            loc4(lang, "4:Next画质", "4:Next畫質", "4:NEXT GFX", "4:Next画質"));
    drawTab(492, 116, tabTt, accentGreen, rgbaPack(24, 108, 68, 250),
            loc4(lang, "5:赛事MOD", "5:賽事MOD", "5:RACE/MOD", "5:レース"));
    drawTab(612, 116, tabSaves, accentGold, rgbaPack(112, 74, 18, 250),
            loc4(lang, "6:存档槽位", "6:存檔槽位", "6:SAVES", "6:セーブ枠"));
    drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 10, 21,
                    "L/R", 13, accentCyan, shadow);

    // Divider above footer + shared v0.88.0 New Year footer badge helper (drawn on ALL 6 tabs!)
    fillRect(buf, kPanelW, kPanelH, 14, 492, kPanelW - 28, 1,
             rgbaPack(70, 88, 118, 200));
    auto drawFooterVersionBadge = [&]() {
        drawTextRightPx(
            buf, kPanelW, kPanelH, kPanelW - 18, 529,
            loc4(lang,
                 "v" RR3_PORT_VERSION " · 滴滴叭叭祝大家新年快乐",
                 "v" RR3_PORT_VERSION " · 滴滴叭叭祝大家新年快樂",
                 "v" RR3_PORT_VERSION " · Happy New Year!",
                 "v" RR3_PORT_VERSION " · 新年あけましておめでとう！"),
            14, accentGold, shadow);
    };

    // -----------------------------------------------------------------------
    // TAB 1: SWITCH SYSTEM & GRAPHICS
    // -----------------------------------------------------------------------
    if (tabSw) {
        constexpr int kStartY = 58;
        constexpr int kStepY = 28;
        constexpr int kRowH = 25;
        auto drawSettingRow = [&](int idx, const char* label, const char* val,
                                  uint32_t valCol, const char* subTag,
                                  bool showArrows) {
            const bool sel = (g_ui.switchRow == idx);
            const int y = kStartY + idx * kStepY;
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                     sel ? rowSelBg : rowBg);
            if (sel) {
                fillRect(buf, kPanelW, kPanelH, 16, y, 6, kRowH, accentCyan);
                drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH, 1,
                           accentCyan);
            }
            const int ty = y + 3;
            drawTextPx(buf, kPanelW, kPanelH, 32, ty, label, 16, textWhite,
                       shadow);
            char valBuf[80]{};
            if (sel && showArrows) {
                std::snprintf(valBuf, sizeof(valBuf), "< %s >", val);
            } else if (sel) {
                std::snprintf(valBuf, sizeof(valBuf), "[ %s ]", val);
            } else {
                std::snprintf(valBuf, sizeof(valBuf), "%s", val);
            }
            const int rightAnchor =
                subTag != nullptr ? (kPanelW - 156) : (kPanelW - 28);
            drawTextRightPx(buf, kPanelW, kPanelH, rightAnchor, ty, valBuf, 16,
                            valCol, shadow);
            if (subTag != nullptr) {
                drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 26, ty + 1,
                                subTag, 13, textDim, shadow);
            }
        };

        const char* liveTag = loc4(lang, "实时", "即時", "LIVE", "即時");
        const char* onTxt = loc4(lang, "开启", "開啟", "ON", "オン");
        const char* offTxt = loc4(lang, "关闭", "關閉", "OFF", "オフ");

        drawSettingRow(0, loc4(lang, "菜单语言", "選單語言", "MENU LANGUAGE", "メニュー言語"),
                       platform::overlayLanguageDisplayName(lang), accentCyan,
                       liveTag, true);
        drawSettingRow(1, loc4(lang, "HD 震动反馈", "HD 震動回饋", "HD RUMBLE", "HD振動"),
                       rumbleLabel(s.rumbleLevel, lang),
                       s.rumbleLevel == platform::RumbleLevel::Off ? textDim
                                                                   : accentGreen,
                       liveTag, true);
        drawSettingRow(2, loc4(lang, "体感转向 (陀螺仪)", "體感轉向 (陀螺儀)", "GYRO STEER", "ジャイロ操作"),
                       s.gyroEnabled ? onTxt : offTxt,
                       s.gyroEnabled ? accentGreen : textDim, "SIXAXIS", true);
        char sensBuf[24]{};
        std::snprintf(sensBuf, sizeof(sensBuf), "%d%%", s.gyroSensitivityPct);
        drawSettingRow(3, loc4(lang, "体感灵敏度", "體感靈敏度", "GYRO SENS", "ジャイロ感度"),
                       sensBuf, accentGold, "40-200%", true);
        drawSettingRow(4, loc4(lang, "体感方向反转", "體感方向反轉", "GYRO INVERT", "ジャイロ反転"),
                       s.gyroInvert ? loc4(lang, "反转", "反轉", "ON", "反転")
                                    : loc4(lang, "正常", "正常", "OFF", "標準"),
                       s.gyroInvert ? accentGold : textDim,
                       liveTag, true);
        char nowRes[32]{};
        std::snprintf(nowRes, sizeof(nowRes), "%dx%d", gfxRealSurfaceWidth(),
                      gfxRealSurfaceHeight());
        drawSettingRow(5, loc4(lang, "分辨率模式", "解析度模式", "RES MODE", "解像度モード"),
                       resModeLabel(s.resolutionMode, lang), accentCyan, nowRes,
                       true);
        const uint32_t gfxCol =
            s.graphicsPreset == platform::GraphicsPreset::UltraExp
                ? accentRed
                : (s.graphicsPreset == platform::GraphicsPreset::SwitchUltra
                       ? accentGold
                       : (s.graphicsPreset == platform::GraphicsPreset::IosPro
                              ? accentCyan
                              : textDim));
        const char* gfxTag =
            s.graphicsPreset == platform::GraphicsPreset::UltraExp
                ? loc4(lang, "实验:重启生效", "實驗:重啟生效", "EXP:NEXT RUN", "実験:再起動")
                : loc4(lang, "重启生效", "重啟生效", "NEXT RUN", "再起動で適用");
        drawSettingRow(6, loc4(lang, "画质预设", "畫質預設", "GRAPHICS", "画質プリセット"),
                       graphicsLabel(s.graphicsPreset, lang), gfxCol, gfxTag,
                       true);
        const uint32_t casCol =
            s.casSharpen == platform::CasSharpenLevel::High
                ? accentGold
                : (s.casSharpen == platform::CasSharpenLevel::Low ? accentGreen
                                                                  : textDim);
        drawSettingRow(7, loc4(lang, "画面锐化 (CAS)", "畫面銳化 (CAS)", "SHARPEN (CAS)", "シャープ化 (CAS)"),
                       casLabel(s.casSharpen, lang), casCol, liveTag, true);
        const uint32_t smokeCol =
            s.smokeLevel == platform::SmokeLevel::DriftMax
                ? accentOrange
                : (s.smokeLevel == platform::SmokeLevel::Thick
                       ? accentGold
                       : (s.smokeLevel == platform::SmokeLevel::Enhanced
                              ? accentGreen
                              : textDim));
        drawSettingRow(8, loc4(lang, "烟雾与粒子特效", "煙霧與粒子特效", "SMOKE & PARTICLES", "煙・パーティクル"),
                       smokeLabel(s.smokeLevel, lang), smokeCol, liveTag, true);
        char nameBuf[48]{};
        if (s.playerName[0] == '\0') {
            std::snprintf(nameBuf, sizeof(nameBuf), "%s",
                          loc4(lang, "默认 (Guest)", "預設 (Guest)", "DEFAULT (GUEST)", "初期値 (Guest)"));
        } else {
            std::snprintf(nameBuf, sizeof(nameBuf), "%.24s", s.playerName);
        }
        drawSettingRow(9, loc4(lang, "车手昵称", "車手暱稱", "PLAYER NAME", "ドライバー名"),
                       nameBuf,
                       s.playerName[0] != '\0' ? accentGold : textDim,
                       loc4(lang, "A修改 X清空", "A修改 X清空", "A:EDIT X:CLR", "A編集 X消去"), false);

        // Row 10: Native 30s Switch Album Recording (Manual TransferMemory)
        const SwitchRecordingStatus recSt = getSwitchRecordingStatus();
        drawSettingRow(
            10, loc4(lang, "原生 30 秒相册录屏", "原生 30 秒相簿錄影", "30s ALBUM CAPTURE", "30秒アルバム録画"),
            s.videoCaptureEnabled
                ? (recSt.nativeInitialized
                       ? loc4(lang, "已开启", "已開啟", "ACTIVE", "有効")
                       : loc4(lang, "开启 (需安装NSP)", "開啟 (需安裝NSP)", "ON (NSP ONLY)", "オン (NSP専用)"))
                : offTxt,
            s.videoCaptureEnabled
                ? (recSt.nativeInitialized ? accentGreen : accentGold)
                : textDim,
            loc4(lang, "长按截图键", "長按截圖鍵", "HOLD CAPTURE", "撮影ボタン長押し"), true);

        // Row 11: Custom-Duration SD Card Hardware Recording (grc:d -> MKV)
        {
            const bool sel = (g_ui.switchRow == 11);
            const int y = kStartY + 11 * kStepY;
            const bool active = recSt.sdActive;
            const uint32_t bg =
                active ? (sel ? rgbaPack(166, 36, 46, 252)
                              : rgbaPack(116, 26, 34, 244))
                       : (sel ? rowSelBg : rgbaPack(28, 38, 56, 240));
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH, bg);
            if (sel || active) {
                fillRect(buf, kPanelW, kPanelH, 16, y, 6, kRowH,
                         active ? accentRed : accentCyan);
                drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH, 1,
                           active ? accentGold : accentCyan);
            }
            const int ty = y + 3;
            drawTextPx(buf, kPanelW, kPanelH, 32, ty,
                       loc4(lang, "SD 卡长录屏 (自定义时长)", "SD 卡長錄影 (自訂時長)",
                            "SD REC (CUSTOM DURATION)", "SD 長時間録画 (カスタム)"),
                       16, textWhite, shadow);
            char recVal[80]{};
            if (active) {
                const uint64_t mb = recSt.bytesWritten / (1024ULL * 1024ULL);
                if (recSt.maxDurationSec > 0) {
                    std::snprintf(recVal, sizeof(recVal),
                                  loc4(lang, "录制中 %d:%02d/%d:%02d (%lluMB)",
                                       "錄製中 %d:%02d/%d:%02d (%lluMB)",
                                       "REC %d:%02d/%d:%02d (%lluMB)",
                                       "録画中 %d:%02d/%d:%02d (%lluMB)"),
                                  recSt.elapsedSec / 60, recSt.elapsedSec % 60,
                                  recSt.maxDurationSec / 60,
                                  recSt.maxDurationSec % 60,
                                  static_cast<unsigned long long>(mb));
                } else {
                    std::snprintf(recVal, sizeof(recVal),
                                  loc4(lang, "录制中 %d:%02d (%lluMB)",
                                       "錄製中 %d:%02d (%lluMB)",
                                       "REC %d:%02d (%lluMB)",
                                       "録画中 %d:%02d (%lluMB)"),
                                  recSt.elapsedSec / 60, recSt.elapsedSec % 60,
                                  static_cast<unsigned long long>(mb));
                }
            } else {
                const char* durLbl =
                    recorder::recordDurationLabel(s.recordDurationSec, lang);
                if (sel) {
                    std::snprintf(recVal, sizeof(recVal), "< %s >", durLbl);
                } else {
                    std::snprintf(recVal, sizeof(recVal), "%s", durLbl);
                }
            }
            drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 156, ty, recVal,
                            16, active ? accentGold : accentCyan, shadow);
            drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 26, ty + 1,
                            active ? loc4(lang, "A停止并保存", "A停止並儲存", "A:STOP+SAVE", "A停止・保存")
                                   : loc4(lang, "A开始 / 左右时长", "A開始 / 左右時長", "A:REC / L-R", "A開始 / 左右"),
                            13, active ? textWhite : textDim, shadow);
        }

        // Row 12: Test HD Rumble
        {
            const bool sel = (g_ui.switchRow == 12);
            const int y = kStartY + 12 * kStepY;
            const uint32_t btnBg = sel ? rgbaPack(28, 128, 152, 250)
                                       : rgbaPack(20, 74, 96, 240);
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH, btnBg);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                       sel ? 2 : 1, sel ? accentGold : accentCyan);
            drawTextCenterPx(buf, kPanelW, kPanelH, kPanelW / 2, y + 3,
                             loc4(lang, "测试 HD 震动脉冲", "測試 HD 震動脈衝",
                                  "TEST HD RUMBLE PULSE", "HD振動テストパルスを送信"),
                             16, textWhite, shadow);
        }

        // Row 13: Dismiss stuck tutorial overlay
        {
            const bool sel = (g_ui.switchRow == 13);
            const int y = kStartY + 13 * kStepY;
            const uint32_t btnBg = sel ? rgbaPack(146, 104, 24, 250)
                                       : rgbaPack(86, 62, 18, 238);
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH, btnBg);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                       sel ? 2 : 1,
                       sel ? accentGold : rgbaPack(220, 170, 56, 255));
            drawTextCenterPx(
                buf, kPanelW, kPanelH, kPanelW / 2, y + 3,
                loc4(lang, "解除教程红手卡死 (防卡死)", "解除教學紅手卡死 (防卡死)",
                     "DISMISS TUTORIAL (UNSTUCK)", "チュートリアル硬直を解除"),
                16, textWhite, shadow);
        }

        // Row 14: One-click Clean Starter Save Reset
        {
            const bool sel = (g_ui.switchRow == 14);
            const int y = kStartY + 14 * kStepY;
            const bool done = (g_ui.resetExitCountdown > 0);
            const bool armed = g_ui.resetSaveArmed;
            const uint32_t btnBg =
                done ? rgbaPack(28, 126, 72, 252)
                     : (armed ? rgbaPack(184, 34, 42, 255)
                              : (sel ? rgbaPack(126, 36, 44, 248)
                                     : rgbaPack(72, 24, 30, 238)));
            const uint32_t btnBorder =
                done ? accentGreen
                     : (armed ? accentGold : (sel ? accentGold : accentRed));
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH, btnBg);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                       (sel || armed) ? 2 : 1, btnBorder);
            const char* btnLabel =
                done ? loc4(lang, "新手存档已重置 - 正在退出...", "新手存檔已重設 - 正在離開...",
                            "SAVE RESET DONE - EXITING...", "セーブ初期化完了 - 終了中...")
                     : (armed ? loc4(lang, "再按一次 A 确认清空旧档并重开新手档！",
                                     "再按一次 A 確認清空舊檔並重開新手檔！",
                                     "PRESS A AGAIN TO WIPE SAVE!",
                                     "もう一度 A を押してセーブ初期化を確定！")
                              : loc4(lang, "一键重置为洁净新手档 (自动备份旧档)",
                                     "一鍵重設為潔淨新手檔 (自動備份舊檔)",
                                     "RESET SAVE (NEW GAME + BACKUP)",
                                     "セーブ初期化 (旧データ自動バックアップ)"));
            drawTextCenterPx(buf, kPanelW, kPanelH, kPanelW / 2, y + 3,
                             btnLabel, 16, textWhite, shadow);
        }

        if (g_ui.statusMsg[0] != '\0') {
            drawTextPx(buf, kPanelW, kPanelH, 20, 498, g_ui.statusMsg, 17,
                       g_ui.statusIsError ? accentRed : accentGreen, shadow);
        } else {
            drawTextPx(
                buf, kPanelW, kPanelH, 20, 500,
                hdVehiclesPackMounted()
                    ? loc4(lang,
                           "自动保存到 rr3-switch.conf | 高清车辆材质包: 已挂载 (rr3hd)",
                           "自動儲存至 rr3-switch.conf | 高清車輛材質包: 已掛載 (rr3hd)",
                           "AUTO-SAVED rr3-switch.conf | HD CAR TEXTURE PACK: ACTIVE (rr3hd)",
                           "rr3-switch.conf へ自動保存 | HD 車両テクスチャ: 有効 (rr3hd)")
                    : loc4(lang,
                           "自动保存到 rr3-switch.conf | 重置新手档会自动备份至 save/reset-backup",
                           "自動儲存至 rr3-switch.conf | 重設新手檔會自動備份至 save/reset-backup",
                           "AUTO-SAVED TO rr3-switch.conf (RESET BACKS UP TO save/reset-backup)",
                           "rr3-switch.conf へ自動保存 (初期化時は save/reset-backup へ退避)"),
                15, hdVehiclesPackMounted() ? accentGreen : textDim, shadow);
        }
        drawTextPx(buf, kPanelW, kPanelH, 20, 529,
                   loc4(lang,
                        "左右:调 A:确认 X:清昵称 L/R:切页 B:关",
                        "左右:調 A:確認 X:清暱稱 L/R:切頁 B:關",
                        "L/R:Adj A:OK X:Clr L/R:Tab B:Close",
                        "左右:調 A:決定 X:消去 L/R:タブ B:閉"),
                   14, textDim, shadow);
        drawFooterVersionBadge();
        return;
    }

    // -----------------------------------------------------------------------
    // TAB 2: DRIVING CONTROLS, CHASE CAM, DRIFT PHYSICS, MANUAL SHIFT & KEYMAP
    // -----------------------------------------------------------------------
    if (tabCtl) {
        constexpr int kStartY = 58;
        constexpr int kStepY = 28;
        constexpr int kRowH = 25;

        if (g_ui.controlsRow < g_ui.controlsScroll) {
            g_ui.controlsScroll = g_ui.controlsRow;
        } else if (g_ui.controlsRow >= g_ui.controlsScroll + kControlsVisibleRows) {
            g_ui.controlsScroll = g_ui.controlsRow - kControlsVisibleRows + 1;
        }
        g_ui.controlsScroll = platform::clampInt(
            g_ui.controlsScroll, 0, kControlsRowCount - kControlsVisibleRows);
        const int visStart = g_ui.controlsScroll;
        const int visEnd = visStart + kControlsVisibleRows;

        auto drawControlRow = [&](int idx, const char* label, const char* val,
                                  uint32_t valCol, const char* subTag,
                                  bool showArrows, bool capturing) {
            if (idx < visStart || idx >= visEnd) {
                return;
            }
            const bool sel = (g_ui.controlsRow == idx);
            const int y = kStartY + (idx - visStart) * kStepY;
            const uint32_t bg =
                capturing ? rgbaPack(168, 42, 42, 252)
                          : (sel ? rowSelBg : rowBg);
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 36, kRowH, bg);
            if (sel || capturing) {
                fillRect(buf, kPanelW, kPanelH, 16, y, 6, kRowH,
                         capturing ? accentGold : accentOrange);
                drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 36, kRowH, 1,
                           capturing ? accentGold : accentOrange);
            }
            const int ty = y + 3;
            drawTextPx(buf, kPanelW, kPanelH, 32, ty, label, 15, textWhite,
                       shadow);
            char valBuf[96]{};
            if (capturing) {
                std::snprintf(valBuf, sizeof(valBuf), "%s",
                              loc4(lang,
                                   "[ 请按下要绑定的键 (-取消) ]",
                                   "[ 請按下要綁定的鍵 (-取消) ]",
                                   "[ PRESS ANY BUTTON (- CANCEL) ]",
                                   "[ 割り当てるボタンを押す (-取消) ]"));
            } else if (sel && showArrows) {
                std::snprintf(valBuf, sizeof(valBuf), "< %s >", val);
            } else if (sel) {
                std::snprintf(valBuf, sizeof(valBuf), "[ %s ]", val);
            } else {
                std::snprintf(valBuf, sizeof(valBuf), "%s", val);
            }
            const int rightAnchor =
                (subTag != nullptr && !capturing) ? (kPanelW - 188) : (kPanelW - 30);
            drawTextRightPx(buf, kPanelW, kPanelH, rightAnchor, ty, valBuf, 15,
                            capturing ? accentGold : valCol, shadow);
            if (subTag != nullptr && !capturing) {
                drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 28, ty + 2,
                                subTag, 12, textDim, shadow);
            }
        };

        const char* onTxt = loc4(lang, "开启", "開啟", "ON", "オン");
        const char* offTxt = loc4(lang, "关闭", "關閉", "OFF", "オフ");

        drawControlRow(0, loc4(lang, "车尾动态视角 (仿极品飞车19)", "車尾動態視角 (仿極品飛車19)",
                               "CHASE CAM (NFS 2015 MOD)", "後方カメラ (NFS 2015 風)"),
                       chaseCamLabel(s.chaseCamStyle, lang),
                       s.chaseCamStyle == platform::ChaseCamStyle::Stock ? textDim : accentCyan,
                       loc4(lang, "实时·Y重置参数", "即時·Y重置參數", "LIVE · Y:RESET", "即時・Y初期化"),
                       true, false);
        char distBuf[24]{};
        std::snprintf(distBuf, sizeof(distBuf), "%d%%", s.nfsCamDistPct);
        drawControlRow(1, loc4(lang, "  ├ NFS19 镜头距离 (越低越近)", "  ├ NFS19 鏡頭距離 (越低越近)",
                               "  ├ NFS19 CAM DISTANCE", "  ├ NFS19 カメラ距離"),
                       distBuf, accentCyan, "65-140%", true, false);
        char hBuf[24]{};
        std::snprintf(hBuf, sizeof(hBuf), "%d%%", s.nfsCamHeightPct);
        drawControlRow(2, loc4(lang, "  ├ NFS19 镜头高度 (低趴贴地)", "  ├ NFS19 鏡頭高度 (低趴貼地)",
                               "  ├ NFS19 CAM HEIGHT", "  ├ NFS19 カメラ高さ"),
                       hBuf, accentCyan, "65-140%", true, false);
        char fovBuf[24]{};
        std::snprintf(fovBuf, sizeof(fovBuf), "%+d\xC2\xB0", s.nfsCamFovOffset);
        drawControlRow(3, loc4(lang, "  ├ NFS19 广角 FOV 偏移", "  ├ NFS19 廣角 FOV 偏移",
                               "  ├ NFS19 WIDE FOV OFFSET", "  ├ NFS19 広角 FOV 補正"),
                       fovBuf, accentGold, "-12..+18\xC2\xB0", true, false);
        char swBuf[24]{};
        std::snprintf(swBuf, sizeof(swBuf), "%d%%", s.nfsCamDriftSwingPct);
        drawControlRow(4, loc4(lang, "  ├ NFS19 甩尾锁定/摆幅", "  ├ NFS19 甩尾鎖定/擺幅",
                               "  ├ NFS19 DRIFT SWING", "  ├ NFS19 ドリフト振れ"),
                       swBuf, accentGreen,
                       loc4(lang, "0%=死锁 150%=狂甩", "0%=鎖定 150%=狂甩", "0%=LOCK 150%=MAX", "0%=固定 150%=最大"),
                       true, false);
        char rlBuf[24]{};
        std::snprintf(rlBuf, sizeof(rlBuf), "%d%%", s.nfsCamRollPct);
        drawControlRow(5, loc4(lang, "  └ NFS19 侧倾与拉近强度", "  └ NFS19 側傾與拉近強度",
                               "  └ NFS19 ROLL & PULL-IN", "  └ NFS19 ロール・接近"),
                       rlBuf, accentViolet, "0-150%", true, false);
        char sfBuf[24]{};
        std::snprintf(sfBuf, sizeof(sfBuf), "%+d cm", s.cockpitSeatForeCm);
        drawControlRow(6, loc4(lang, "驾驶舱座椅前后调节", "駕駛艙座椅前後調整",
                               "COCKPIT SEAT FORE/AFT", "コックピット座席前後"),
                       sfBuf, s.cockpitSeatForeCm == 0 ? textDim : accentCyan,
                       "-8..+14cm", true, false);
        char shBuf[24]{};
        std::snprintf(shBuf, sizeof(shBuf), "%+d cm", s.cockpitSeatHeightCm);
        drawControlRow(7, loc4(lang, "驾驶舱座椅高低调节", "駕駛艙座椅高低調整",
                               "COCKPIT SEAT HEIGHT", "コックピット座席高さ"),
                       shBuf, s.cockpitSeatHeightCm == 0 ? textDim : accentCyan,
                       "-10..+4cm", true, false);
        char cfBuf[24]{};
        std::snprintf(cfBuf, sizeof(cfBuf), "%+d\xC2\xB0", s.cockpitFovOffset);
        drawControlRow(8, loc4(lang, "第一人称/驾驶舱 FOV 广角", "第一人稱/駕駛艙 FOV 廣角",
                               "COCKPIT / 1P VIEW FOV", "コックピット / 1人称 FOV"),
                       cfBuf, s.cockpitFovOffset == 0 ? textDim : accentGold,
                       "-15..+20\xC2\xB0", true, false);
        char laBuf[24]{};
        std::snprintf(laBuf, sizeof(laBuf), "%d%%", s.cockpitLookApexPct);
        drawControlRow(9, loc4(lang, "驾驶舱动态看弯与头部晃动", "駕駛艙動態看彎與頭部晃動",
                               "COCKPIT LOOK-TO-APEX", "コックピット視線追従"),
                       laBuf, s.cockpitLookApexPct == 0 ? textDim : accentGreen,
                       "0-150% · Y重置", true, false);
        drawControlRow(10, loc4(lang, "雨天挡风玻璃双雨刷", "雨天擋風玻璃雙雨刷",
                                "WINDSHIELD WIPERS", "フロントワイパー速度"),
                       wiperModeLabel(s.wiperMode, lang),
                       s.wiperMode == platform::WiperMode::Off
                           ? textDim
                           : (s.wiperMode == platform::WiperMode::Fast ? accentGold : accentCyan),
                       loc4(lang, "驾驶舱雨天实时", "駕駛艙雨天即時", "COCKPIT RAIN", "車内雨天即時"),
                       true, false);
        drawControlRow(11, loc4(lang, "漂移与拉力物理手感", "甩尾與拉力物理手感",
                                "DRIFT & RALLY PHYSICS", "ドリフト＆ラリー物理"),
                       driftPhysicsLabel(s.driftPhysicsMode, lang),
                       s.driftPhysicsMode == platform::DriftPhysicsMode::Stock
                           ? textDim
                           : (s.driftPhysicsMode == platform::DriftPhysicsMode::ProDrift
                                  ? accentGold
                                  : (s.driftPhysicsMode == platform::DriftPhysicsMode::RallyLoose
                                         ? accentOrange : accentGreen)),
                       loc4(lang, "实时·含路面变化", "即時·含路面變化", "LIVE + SURFACE", "即時・路面連動"),
                       true, false);
        drawControlRow(12, loc4(lang, "变速箱换挡模式", "變速箱換檔模式", "TRANSMISSION", "シフトモード"),
                       s.manualTransmission
                           ? loc4(lang, "手动拨片换挡", "手動撥片換檔", "MANUAL PADDLE", "マニュアル (パドル)")
                           : loc4(lang, "自动挡", "自動檔", "AUTOMATIC", "オートマ"),
                       s.manualTransmission ? accentGold : accentCyan,
                       loc4(lang, "实时(正规赛可用)", "即時(正規賽可用)", "LIVE", "即時 (レース対応)"), true, false);
        drawControlRow(13, loc4(lang, "右摇杆线性油门/刹车", "右搖桿線性油門/煞車", "R-STICK LINEAR PEDAL", "Rスティック線形ペダル"),
                       s.rightStickPedal ? onTxt : offTxt,
                       s.rightStickPedal ? accentGreen : textDim,
                       loc4(lang, "上推油门/下拉刹车", "上推油門/下拉煞車", "UP:THR DN:BRK", "上:加速 下:減速"), true, false);
        drawControlRow(14, loc4(lang, "官方方向盘模式 (Joy-Con)", "官方方向盤模式 (Joy-Con)", "JOY-CON WHEEL MODE", "Joy-Con ハンドルモード"),
                       s.joyconWheelMode ? onTxt : offTxt,
                       s.joyconWheelMode ? accentGreen : textDim,
                       loc4(lang, "横握体感+SL/SR", "橫握體感+SL/SR", "HORIZ GYRO+SL/SR", "横持ちジャイロ+SL/SR"), true, false);
        char dzBuf[24]{};
        std::snprintf(dzBuf, sizeof(dzBuf), "%d%%", s.steerDeadzonePct);
        drawControlRow(15, loc4(lang, "转向摇杆死区", "轉向搖桿死區", "STEER DEADZONE", "ステア不感帯"), dzBuf,
                       accentCyan, "0-25%", true, false);
        char curveBuf[32]{};
        std::snprintf(curveBuf, sizeof(curveBuf), "%.2f%s",
                      static_cast<double>(s.steerCurvePct) / 100.0,
                      s.steerCurvePct == 100 ? loc4(lang, " (线性)", " (線性)", " (LIN)", " (線形)") : "");
        drawControlRow(16, loc4(lang, "转向灵敏曲线", "轉向靈敏曲線", "STEER CURVE", "ステア感度カーブ"), curveBuf,
                       accentGold, "1.00-2.00", true, false);

        struct KeyRowDesc {
            int row;
            const char* zhS;
            const char* zhT;
            const char* en;
            const char* ja;
            platform::SwitchBindButton val;
            uint32_t col;
        };
        const KeyRowDesc keyRows[7] = {
            {kControlsKeyRowFirst + 0, "自定义按键: 油门", "自訂按鍵: 油門", "KEY: THROTTLE", "キー設定: アクセル", s.keyThrottle, accentGreen},
            {kControlsKeyRowFirst + 1, "自定义按键: 刹车/倒车", "自訂按鍵: 煞車/倒車", "KEY: BRAKE", "キー設定: ブレーキ/バック", s.keyBrake, accentRed},
            {kControlsKeyRowFirst + 2, "自定义按键: 升挡拨片", "自訂按鍵: 升檔撥片", "KEY: UPSHIFT", "キー設定: シフトアップ", s.keyUpshift, accentGold},
            {kControlsKeyRowFirst + 3, "自定义按键: 降挡拨片", "自訂按鍵: 降檔撥片", "KEY: DOWNSHIFT", "キー設定: シフトダウン", s.keyDownshift, accentGold},
            {kControlsKeyRowFirst + 4, "自定义按键: 切换视角", "自訂按鍵: 切換視角", "KEY: CAMERA", "キー設定: カメラ切替", s.keyCamera, accentCyan},
            {kControlsKeyRowFirst + 5, "自定义按键: 后视镜", "自訂按鍵: 後視鏡", "KEY: REAR VIEW", "キー設定: バックミラー", s.keyRearView, accentCyan},
            {kControlsKeyRowFirst + 6, "自定义按键: 暂停比赛", "自訂按鍵: 暫停比賽", "KEY: PAUSE", "キー設定: ポーズ", s.keyPause, textWhite},
        };
        const char* bindHint = loc4(lang, "A录制 / 左右切换", "A錄製 / 左右切換", "A:BIND / L-R", "A登録 / 左右切替");
        for (const KeyRowDesc& kr : keyRows) {
            drawControlRow(kr.row, loc4(lang, kr.zhS, kr.zhT, kr.en, kr.ja),
                           platform::switchBindButtonDisplayName(kr.val, lang),
                           kr.col, bindHint,
                           true, g_ui.capturingKeyRow == kr.row);
        }

        // Row 24: Presets (Reset Default / Joy-Con Wheel Preset)
        if (kControlsPresetRow >= visStart && kControlsPresetRow < visEnd) {
            const bool sel = (g_ui.controlsRow == kControlsPresetRow);
            const int y = kStartY + (kControlsPresetRow - visStart) * kStepY;
            const uint32_t btnBg = sel ? rgbaPack(136, 76, 28, 250)
                                       : rgbaPack(76, 44, 20, 238);
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 36, kRowH, btnBg);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 36, kRowH,
                       sel ? 2 : 1, sel ? accentGold : accentOrange);
            drawTextCenterPx(
                buf, kPanelW, kPanelH, (kPanelW - 4) / 2, y + 3,
                loc4(lang,
                     "A:恢复默认手柄键位    |    X:一键套用官方方向盘键位 (SR油门/SL刹车)",
                     "A:恢復預設手把鍵位    |    X:一鍵套用官方方向盤鍵位 (SR油門/SL煞車)",
                     "A:RESET DEFAULT KEYS    |    X:JOY-CON WHEEL PRESET (SR/SL)",
                     "A:標準キーに戻す    |    X:Joy-Con ハンドル設定 (SR/SL)"),
                15, textWhite, shadow);
        }

        // Crisp 4px vertical scrollbar at right edge of Tab 2 list
        {
            const int trackX = kPanelW - 12;
            const int trackY = kStartY;
            const int trackH = kControlsVisibleRows * kStepY - (kStepY - kRowH);
            fillRect(buf, kPanelW, kPanelH, trackX, trackY, 4, trackH, rgbaPack(48, 56, 70, 200));
            const int thumbH = (trackH * kControlsVisibleRows) / kControlsRowCount;
            const int maxScroll = kControlsRowCount - kControlsVisibleRows;
            const int thumbY = trackY + ((trackH - thumbH) * visStart) / (maxScroll > 0 ? maxScroll : 1);
            fillRect(buf, kPanelW, kPanelH, trackX, thumbY, 4, thumbH, accentOrange);
        }

        if (g_ui.statusMsg[0] != '\0') {
            drawTextPx(buf, kPanelW, kPanelH, 20, 498, g_ui.statusMsg, 17,
                       g_ui.statusIsError ? accentRed : accentGreen, shadow);
        } else {
            drawTextPx(
                buf, kPanelW, kPanelH, 20, 500,
                loc4(lang,
                     "调节 NFS19 参数自动开启车尾动态视角；列表可上下滚动，配置实时保存",
                     "調整 NFS19 參數自動開啟車尾動態視角；清單可上下捲動，設定即時儲存",
                     "Adjusting NFS19 sliders auto-enables Chase Cam; scroll down for keys",
                     "NFS19 設定変更で自動ON・上下スクロールでキー設定へ移動"),
                15, textDim, shadow);
        }
        drawTextPx(buf, kPanelW, kPanelH, 20, 529,
                   loc4(lang,
                        "上下:滚动 左右:调 A:改键 Y:重置镜头 X:方向盘 B:关",
                        "上下:捲動 左右:調 A:改鍵 Y:重置鏡頭 X:方向盤 B:關",
                        "U/D:Row L/R:Adj A:Bind Y:Reset X:Wheel B:Close",
                        "上下:選択 左右:調 A:登録 Y:初期化 X:ハンドル B:閉"),
                   14, textDim, shadow);
        drawFooterVersionBadge();
        return;
    }

    // -----------------------------------------------------------------------
    // TAB 3: REAL RACING NEXT VISUAL STUDIO & PSEUDO-RT SHADERS (ALL LIVE)
    // -----------------------------------------------------------------------
    if (tabNext) {
        constexpr int kStartY = 56;
        constexpr int kStepY = 25;
        constexpr int kRowH = 23;

        auto drawNextRow = [&](int idx, const char* label, const char* val,
                               uint32_t valCol, const char* subTag) {
            const bool sel = (g_ui.nextRow == idx);
            const int y = kStartY + idx * kStepY;
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                     sel ? rgbaPack(68, 42, 114, 248) : rowBg);
            if (sel) {
                fillRect(buf, kPanelW, kPanelH, 16, y, 6, kRowH, accentViolet);
                drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH, 1,
                           accentViolet);
            }
            const int ty = y + 5;
            drawTextPx(buf, kPanelW, kPanelH, 32, ty, label, 16, textWhite,
                       shadow);
            char valBuf[80]{};
            if (sel) {
                std::snprintf(valBuf, sizeof(valBuf), "< %s >", val);
            } else {
                std::snprintf(valBuf, sizeof(valBuf), "%s", val);
            }
            drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 154, ty, valBuf,
                            16, valCol, shadow);
            if (subTag != nullptr) {
                drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 26, ty + 1,
                                subTag, 13, textDim, shadow);
            }
        };

        const char* liveTag = loc4(lang, "实时", "即時", "LIVE", "即時");
        const char* glslTag = loc4(lang, "实时着色器", "即時著色器", "LIVE GLSL", "即時GLSL");
        const char* depthTag = loc4(lang, "实时深度", "即時深度", "LIVE DEPTH", "即時深度");

        const uint32_t styleCol =
            s.nextStyle == platform::NextLookStyle::Off
                ? textDim
                : (s.nextStyle == platform::NextLookStyle::Cinema
                       ? accentOrange
                       : (s.nextStyle == platform::NextLookStyle::Vivid
                              ? accentGold
                              : accentViolet));
        drawNextRow(0, loc4(lang, "Next 电影色彩风格", "Next 電影色彩風格", "NEXT LOOK STYLE", "Next ルックスタイル"),
                    nextStyleLabel(s.nextStyle, lang), styleCol, liveTag);

        const uint32_t acesCol =
            s.acesToneMap == platform::AcesToneMapLevel::Off
                ? textDim
                : (s.acesToneMap == platform::AcesToneMapLevel::Strong
                       ? accentGold
                       : accentGreen);
        drawNextRow(1, loc4(lang, "ACES 电影色调映射", "ACES 電影色調映射", "ACES TONE MAP", "ACES トーンマップ"),
                    acesLabel(s.acesToneMap, lang), acesCol, liveTag);

        const uint32_t bloomCol =
            s.bloomLevel == platform::BloomLevel::Off
                ? textDim
                : (s.bloomLevel == platform::BloomLevel::Strong
                       ? accentOrange
                       : (s.bloomLevel == platform::BloomLevel::Cinema
                              ? accentGold
                              : accentGreen));
        drawNextRow(2, loc4(lang, "物理高光泛光 (Bloom)", "物理高光泛光 (Bloom)", "HDR BLOOM", "HDR ブルーム"),
                    bloomLabel(s.bloomLevel, lang), bloomCol, liveTag);

        const uint32_t ccCol =
            s.clearcoatLevel == platform::ClearcoatLevel::Off
                ? textDim
                : (s.clearcoatLevel == platform::ClearcoatLevel::Mirror
                       ? accentCyan
                       : accentGreen);
        drawNextRow(3, loc4(lang, "车漆伪光追清漆反射", "車漆偽光追清漆反射", "CLEARCOAT (P-RT)", "車体クリアコート (擬似RT)"),
                    clearcoatLabel(s.clearcoatLevel, lang), ccCol, glslTag);

        const uint32_t roadCol =
            s.trackSurface == platform::TrackSurfaceMode::Dry
                ? textDim
                : (s.trackSurface == platform::TrackSurfaceMode::Wet
                       ? accentCyan
                       : accentGreen);
        drawNextRow(4, loc4(lang, "伪光追反光赛道表面", "偽光追反光賽道表面", "TRACK SURFACE (P-RT)", "路面質感・反射 (擬似RT)"),
                    trackSurfaceLabel(s.trackSurface, lang), roadCol, glslTag);

        const uint32_t giCol =
            s.fakeGiLevel == platform::FakeGiLevel::Off
                ? textDim
                : (s.fakeGiLevel == platform::FakeGiLevel::Sky ? accentCyan
                                                               : accentGreen);
        drawNextRow(5, loc4(lang, "环境天光补光 (Fake GI)", "環境天光補光 (Fake GI)", "FAKE SKY GI", "環境スカイ補光 (Fake GI)"),
                    fakeGiLabel(s.fakeGiLevel, lang), giCol, glslTag);

        const uint32_t metalCol =
            s.metalPbrLevel == platform::MetalPbrLevel::Off
                ? textDim
                : (s.metalPbrLevel == platform::MetalPbrLevel::Chrome
                       ? accentCyan
                       : accentGreen);
        drawNextRow(6, loc4(lang, "金属材质 PBR (防滚架/护栏)", "金屬材質 PBR (防滾架/護欄)", "METAL PBR (CAGE/FENCE)", "金属 PBR (ロールケージ/柵)"),
                    metalPbrLabel(s.metalPbrLevel, lang), metalCol, glslTag);

        const uint32_t ssaoCol =
            s.ssaoLevel == platform::SsaoLevel::Off
                ? textDim
                : (s.ssaoLevel == platform::SsaoLevel::Strong ? accentGold
                                                              : accentGreen);
        drawNextRow(7, loc4(lang, "深度接触阴影 (SSAO + 空气透视)", "深度接觸陰影 (SSAO + 空氣透視)", "DEPTH SSAO + AERIAL", "深度 SSAO + 大気遠近感"),
                    ssaoLabel(s.ssaoLevel, lang), ssaoCol, depthTag);

        const uint32_t ssrCol =
            s.ssrMode == platform::SsrMode::Off
                ? textDim
                : (s.ssrMode == platform::SsrMode::Always ? accentCyan
                                                          : accentGreen);
        drawNextRow(8, loc4(lang, "路面屏幕空间反射 (SSR)", "路面螢幕空間反射 (SSR)", "ROAD SCREEN REFLECT (SSR)", "路面スクリーン反射 (SSR)"),
                    ssrLabel(s.ssrMode, lang), ssrCol, depthTag);

        const uint32_t fxaaCol = s.fxaaEnabled ? accentGreen : textDim;
        drawNextRow(9, loc4(lang, "FXAA 3.11 抗锯齿 (锐化前置)", "FXAA 3.11 抗鋸齒 (銳化前置)", "FXAA 3.11 EDGE AA", "FXAA 3.11 アンチエイリアス"),
                    s.fxaaEnabled ? loc4(lang, "开启", "開啟", "ON", "オン")
                                  : loc4(lang, "关闭", "關閉", "OFF", "オフ"),
                    fxaaCol, liveTag);

        const uint32_t casCol =
            s.casSharpen == platform::CasSharpenLevel::High
                ? accentGold
                : (s.casSharpen == platform::CasSharpenLevel::Low ? accentGreen
                                                                  : textDim);
        drawNextRow(10, loc4(lang, "画面锐化 (AMD CAS)", "畫面銳化 (AMD CAS)", "SHARPEN (AMD CAS)", "シャープ化 (AMD CAS)"),
                    casLabel(s.casSharpen, lang), casCol, liveTag);

        const uint32_t smokeCol =
            s.smokeLevel == platform::SmokeLevel::DriftMax
                ? accentOrange
                : (s.smokeLevel == platform::SmokeLevel::Thick
                       ? accentGold
                       : (s.smokeLevel == platform::SmokeLevel::Enhanced
                              ? accentGreen
                              : textDim));
        drawNextRow(11, loc4(lang, "烟雾与粒子特效", "煙霧與粒子特效", "SMOKE & PARTICLES", "煙・パーティクル"),
                    smokeLabel(s.smokeLevel, lang), smokeCol,
                    loc4(lang, "实时热重载", "即時熱重載", "LIVE RELOAD", "即時反映"));

        const char* weatherTxt = weatherModeLabel(s.weatherMode, lang);
        const uint32_t wCol =
            (s.weatherMode == platform::WeatherMode::Sunset) ? accentOrange
            : ((s.weatherMode == platform::WeatherMode::Rain || s.weatherMode == platform::WeatherMode::Thunderstorm) ? accentCyan
               : (s.weatherMode == platform::WeatherMode::Cycle ? accentGold
                  : (s.weatherMode == platform::WeatherMode::Auto ? textDim : accentGreen)));
        drawNextRow(12, loc4(lang, "动态天气与时段", "動態天氣與時段", "WEATHER & TOD", "天気・時間帯"),
                    weatherTxt, wCol,
                    loc4(lang, "实时·含物理音效", "即時·含物理音效", "LIVE + SFX", "即時・音物理"));

        auto drawNextBtn = [&](int idx, const char* label, uint32_t bgNormal,
                               uint32_t bgSel, uint32_t borderNormal) {
            const bool sel = (g_ui.nextRow == idx);
            const int y = kStartY + idx * kStepY;
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                     sel ? bgSel : bgNormal);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                       sel ? 2 : 1, sel ? accentGold : borderNormal);
            drawTextCenterPx(buf, kPanelW, kPanelH, kPanelW / 2, y + 4, label,
                             15, textWhite, shadow);
        };

        drawNextBtn(13,
                    loc4(lang,
                         "一键套用「掌机高帧流畅预设」(关 SSAO/FXAA/Bloom · 保留电影色与清漆)",
                         "一鍵套用「掌機高幀流暢預設」(關 SSAO/FXAA/Bloom · 保留電影色與清漆)",
                         "APPLY HANDHELD SMOOTH PRESET (OFF SSAO/FXAA/BLOOM · KEEP COLOR)",
                         "「携帯モード高FPS」プリセット適用 (SSAO/FXAA/Bloom OFF)"),
                    rgbaPack(22, 82, 52, 244), rgbaPack(36, 138, 84, 252),
                    accentGreen);
        drawNextBtn(14,
                    loc4(lang,
                         "一键套用「Real Racing Next 写实预设」",
                         "一鍵套用「Real Racing Next 寫實預設」",
                         "APPLY REAL RACING NEXT REALISM PRESET",
                         "「Real Racing Next リアル」プリセットを適用"),
                    rgbaPack(56, 32, 92, 240), rgbaPack(106, 52, 164, 252),
                    accentViolet);
        drawNextBtn(15,
                    loc4(lang,
                         "一键套用「雨后真倒影大片预设」(SSR + 镜面赛道 + 铬钢)",
                         "一鍵套用「雨後真倒影大片預設」(SSR + 鏡面賽道 + 鉻鋼)",
                         "APPLY WET SSR SHOWCASE (SSR + WET MIRROR + CHROME)",
                         "「ウェット鏡面 SSR」プリセットを適用 (SSR + 鏡面路面)"),
                    rgbaPack(22, 68, 96, 240), rgbaPack(34, 126, 164, 252),
                    accentCyan);
        drawNextBtn(16,
                    loc4(lang,
                         "一键恢复「原版纯净画质」 (方便随时 A/B 对比)",
                         "一鍵恢復「原版純淨畫質」 (方便隨時 A/B 對比)",
                         "RESET TO PURE STOCK VISUALS (LIVE A/B COMPARE)",
                         "「オリジナル標準画質」に戻す (即時 A/B 比較用)"),
                    rgbaPack(46, 52, 64, 236), rgbaPack(86, 96, 114, 248),
                    textDim);

        if (g_ui.statusMsg[0] != '\0') {
            drawTextPx(buf, kPanelW, kPanelH, 20, 498, g_ui.statusMsg, 17,
                       g_ui.statusIsError ? accentRed : accentGreen, shadow);
        } else {
            drawTextPx(
                buf, kPanelW, kPanelH, 20, 500,
                loc4(lang,
                     "全部画质与伪光追着色器均实时生效并自动保存至 rr3-switch.conf，无需重启！",
                     "全部畫質與偽光追著色器均即時生效並自動儲存至 rr3-switch.conf，無需重啟！",
                     "ALL NEXT SHADERS & POST-PROCESS APPLY LIVE & AUTO-SAVE TO rr3-switch.conf!",
                     "全シェーダー・ポスト処理は即時反映＆ rr3-switch.conf へ自動保存されます！"),
                15, accentViolet, shadow);
        }
        drawTextPx(buf, kPanelW, kPanelH, 20, 529,
                   loc4(lang,
                        "上下:选行 左右/A:实时调 L/R:切页 B:关",
                        "上下:選行 左右/A:即時調 L/R:切頁 B:關",
                        "U/D:Row L/R/A:Live Adj L/R:Tab B:Close",
                        "上下:選択 左右/A:即時調 L/R:タブ B:閉"),
                   14, textDim, shadow);
        drawFooterVersionBadge();
        return;
    }

    // -----------------------------------------------------------------------
    // TAB 4: FULL CUSTOM RACE (11 MODES), DRAFTING, OPPONENTS & AC MOD LOADER
    // -----------------------------------------------------------------------
    if (tabTt) {
        constexpr int kStartY = 57;
        constexpr int kStepY = 27;
        constexpr int kRowH = 24;

        const int tCount = timeTrialTrackCount();
        const int tIdx = timeTrialFindTrackIndex(s.timeTrialTrackId);
        const TimeTrialTrackEntry* curTrack =
            (tIdx >= 0) ? timeTrialTrackAt(tIdx) : nullptr;
        const InstalledModInfo* actCar = modManagerActiveCar();
        const InstalledModInfo* actTrk = modManagerActiveTrack();
        const int carModsN = modManagerCarCount();
        const int trkModsN = modManagerTrackCount();

        TimeTrialRecord pbRec{};
        const bool hasPb = timeTrialLookupRecord(s.timeTrialTrackId, &pbRec);

        const int rMode = platform::clampInt(s.customRaceMode, 0, platform::kCustomRaceModeCount - 1);
        const bool modeUsesOpps = (rMode == 2 || rMode == 3 || rMode == 4 || rMode == 5 || rMode == 9 || rMode == 10);
        const bool modeFixedOneOpp = (rMode == 4 || rMode == 9);
        const bool modeUsesLaps = (rMode == 2 || rMode == 3 || rMode == 4 || rMode == 5 || rMode == 6);
        const bool modeUsesGrid = (rMode == 2 || rMode == 3 || rMode == 4 || (rMode == 10 && s.customRaceOpponents > 0));
        const int effOpps = !modeUsesOpps ? 0
                            : (modeFixedOneOpp ? 1
                               : (rMode == 3 ? platform::clampInt(s.customRaceOpponents, 2, 21)
                                  : (rMode == 10 ? platform::clampInt(s.customRaceOpponents, 0, 21)
                                     : platform::clampInt(s.customRaceOpponents, 1, 21))));
        const int totalGrid = effOpps + 1;
        const int effGrid = modeUsesGrid
                                ? ((s.customRaceGridPos <= 0 || s.customRaceGridPos > totalGrid)
                                       ? totalGrid
                                       : s.customRaceGridPos)
                                : 1;

        auto drawTtRow = [&](int idx, const char* label, const char* val,
                             uint32_t valCol, bool showArrows) {
            const bool sel = (g_ui.ttRow == idx);
            const int y = kStartY + idx * kStepY;
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                     sel ? rowSelBg : rowBg);
            if (sel) {
                fillRect(buf, kPanelW, kPanelH, 16, y, 6, kRowH, accentGreen);
                drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH, 1,
                           accentGreen);
            }
            const int ty = y + 4;
            drawTextPx(buf, kPanelW, kPanelH, 30, ty, label, 14, textWhite, shadow);
            char valBuf[112]{};
            if (sel && showArrows) {
                std::snprintf(valBuf, sizeof(valBuf), "< %s >", val);
            } else if (sel) {
                std::snprintf(valBuf, sizeof(valBuf), "[ %s ]", val);
            } else {
                std::snprintf(valBuf, sizeof(valBuf), "%s", val);
            }
            drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 26, ty, valBuf, 14,
                            valCol, shadow);
        };

        auto drawTtAction = [&](int idx, const char* label, uint32_t bgN,
                                uint32_t bgS, uint32_t borderN) {
            const bool sel = (g_ui.ttRow == idx);
            const int y = kStartY + idx * kStepY;
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                     sel ? bgS : bgN);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kRowH,
                       sel ? 2 : 1, sel ? accentGold : borderN);
            drawTextCenterPx(buf, kPanelW, kPanelH, kPanelW / 2, y + 4, label,
                             15, textWhite, shadow);
        };

        // Row 0: Prominent Launch Custom Race / Time Trial Button
        char launchLabel[144]{};
        if (effOpps > 0) {
            std::snprintf(launchLabel, sizeof(launchLabel),
                          loc4(lang,
                               ">> 立即启动: %s (%d圈 · %d AI · P%d/%d%s)",
                               ">> 立即啟動: %s (%d圈 · %d AI · P%d/%d%s)",
                               ">> LAUNCH %s (%dL · %d AI · P%d/%d%s)",
                               ">> 開始: %s (%d周 · %d AI · P%d/%d%s)"),
                          customRaceModeShortLabel(rMode, lang),
                          modeUsesLaps ? s.customRaceLaps : 1, effOpps, effGrid, totalGrid,
                          s.customRaceDrafting ? loc4(lang, " · 尾流", " · 尾流", " · DRAFT", " · 尾流") : "");
        } else {
            std::snprintf(launchLabel, sizeof(launchLabel),
                          loc4(lang,
                               ">> 立即启动: %s (单车 · 实时圈速/分段)",
                               ">> 立即啟動: %s (單車 · 即時圈速/分段)",
                               ">> LAUNCH %s (SOLO · LIVE DELTA)",
                               ">> 開始: %s (単独 · デルタ計測)"),
                          customRaceModeShortLabel(rMode, lang));
        }
        drawTtAction(0, launchLabel,
                     effOpps > 0 ? rgbaPack(96, 62, 18, 245) : rgbaPack(22, 92, 54, 245),
                     effOpps > 0 ? rgbaPack(166, 108, 28, 255) : rgbaPack(36, 152, 86, 255),
                     effOpps > 0 ? accentGold : accentGreen);

        // Row 1: Race Mode (All 11 safe RR3 GameModes)
        drawTtRow(1, loc4(lang, "比赛模式 (11种)", "比賽模式 (11種)", "RACE MODE (11 MODES)", "レースモード (11種)"),
                  customRaceModeLabel(rMode, lang),
                  effOpps > 0 ? accentGold : accentCyan, true);

        // Row 2: Target Track (all 256 live RR3 tracks incl. Day/Evening/Morning/Night + AC Tracks)
        char trkLabel[112]{};
        if (curTrack != nullptr) {
            if (curTrack->isModOverride) {
                const InstalledModInfo* tm = modManagerActiveTrack();
                const char* locT = (tm != nullptr)
                    ? localizedModTrackName(tm->id, tm->name, static_cast<int>(lang))
                    : curTrack->name;
                std::snprintf(trkLabel, sizeof(trkLabel), "[#%d] %s",
                              curTrack->trackId, locT);
            } else {
                char locName[96]{};
                formatLocalizedStockTrackName(curTrack->rawVenue, curTrack->rawVariant,
                                              curTrack->name, static_cast<int>(lang),
                                              locName, sizeof(locName));
                std::snprintf(trkLabel, sizeof(trkLabel), "[#%d] %.44s",
                              curTrack->trackId, locName);
            }
        } else {
            std::snprintf(trkLabel, sizeof(trkLabel), "[#%d] %s",
                          s.timeTrialTrackId,
                          loc4(lang, "布兰兹哈奇 · 印地短道", "布蘭茲哈奇 · 印地短道",
                               "Brands Hatch Indy", "ブランズハッチ・インディ"));
        }
        drawTtRow(2, loc4(lang, "赛道与时段 (A:图形选图)", "賽道與時段 (A:圖形選圖)", "TRACK & TOD (A:GALLERY)", "コース・時間帯 (A:一覧)"),
                  trkLabel,
                  (curTrack != nullptr && curTrack->isModOverride) ? accentGreen : accentGold,
                  true);

        // Row 3: Laps (1..20)
        char lapsBuf[64]{};
        if (modeUsesLaps) {
            std::snprintf(lapsBuf, sizeof(lapsBuf),
                          loc4(lang, "%d 圈", "%d 圈", "%d LAPS", "%d 周"), s.customRaceLaps);
        } else {
            std::snprintf(lapsBuf, sizeof(lapsBuf), "%s",
                          (rMode == 0 || rMode == 10)
                              ? loc4(lang, "无限圈 (自由刷圈)", "無限圈 (自由刷圈)", "UNLIMITED", "無制限")
                              : loc4(lang, "1 圈 (模式固定)", "1 圈 (模式固定)", "1 LAP (MODE FIXED)", "1 周 (固定)"));
        }
        drawTtRow(3, loc4(lang, "赛事圈数 (1~20)", "賽事圈數 (1~20)", "RACE LAPS (1-20)", "周回数 (1~20)"),
                  lapsBuf, modeUsesLaps ? accentCyan : textDim, true);

        // Row 4: AI Opponents (0..21)
        char oppBuf[64]{};
        if (modeUsesOpps) {
            std::snprintf(oppBuf, sizeof(oppBuf),
                          loc4(lang, "%d 台 AI 对手 (共 %d 车)",
                               "%d 台 AI 對手 (共 %d 車)",
                               "%d AI (%d GRID)",
                               "AI %d 台 (計 %d 台)"),
                          effOpps, totalGrid);
        } else {
            std::snprintf(oppBuf, sizeof(oppBuf), "%s",
                          loc4(lang, "0 AI (单车模式)", "0 AI (單車模式)", "0 AI (SOLO)", "0 AI (単独)"));
        }
        drawTtRow(4, loc4(lang, "AI 对手数量 (0~21)", "AI 對手數量 (0~21)", "AI OPPONENTS (0-21)", "AI 対戦車数 (0~21)"),
                  oppBuf, modeUsesOpps ? accentGreen : textDim, true);

        // Row 5: Starting Grid Position (P1..P22 / Last)
        char gridBuf[64]{};
        if (modeUsesGrid) {
            if (effGrid == 1) {
                std::snprintf(gridBuf, sizeof(gridBuf),
                              loc4(lang, "P1 / %d (杆位)", "P1 / %d (桿位)",
                                   "P1 / %d (POLE)", "P1 / %d (ポール)"), totalGrid);
            } else if (effGrid >= totalGrid) {
                std::snprintf(gridBuf, sizeof(gridBuf),
                              loc4(lang, "P%d / %d (末位)", "P%d / %d (末位)",
                                   "P%d / %d (LAST)", "P%d / %d (最後尾)"), effGrid, totalGrid);
            } else {
                std::snprintf(gridBuf, sizeof(gridBuf),
                              loc4(lang, "第 P%d / %d 位", "第 P%d / %d 位",
                                   "START P%d / %d", "グリッド P%d / %d"), effGrid, totalGrid);
            }
        } else {
            std::snprintf(gridBuf, sizeof(gridBuf), "%s",
                          loc4(lang, "默认发车位", "預設起跑位", "DEFAULT START", "標準スタート"));
        }
        drawTtRow(5, loc4(lang, "发车顺位 (P1~P22)", "起跑順位 (P1~P22)", "STARTING GRID", "スタート順位"),
                  gridBuf, modeUsesGrid ? accentGold : textDim, true);

        // Row 6: Opponent Car Roster (Auto / One-Make / GT3 / Hyper / Custom IDs)
        char oppCarBuf[96]{};
        customOpponentPresetLabel(s.customRaceOpponentPreset, s.customRaceOpponentIds,
                                  lang, oppCarBuf, sizeof(oppCarBuf));
        drawTtRow(6, loc4(lang, "对手车辆阵容", "對手車輛陣容", "OPPONENT CARS", "対戦車種指定"),
                  oppCarBuf,
                  (modeUsesOpps && s.customRaceOpponentPreset > 0) ? accentCyan
                                                                   : (modeUsesOpps ? textWhite : textDim),
                  true);

        // Row 7: Drafting / Slipstreaming (ON / OFF across all modes)
        drawTtRow(7, loc4(lang, "尾流加速 (Drafting)", "尾流加速 (Drafting)", "DRAFTING / SLIPSTREAM", "スリップストリーム"),
                  s.customRaceDrafting
                      ? loc4(lang, "开启 (全模式尾流加速)", "開啟 (全模式尾流加速)", "ON (ALL MODES)", "オン (全モード有効)")
                      : loc4(lang, "关闭 (原版默认)", "關閉 (原版預設)", "OFF (STOCK)", "オフ (標準)"),
                  s.customRaceDrafting ? accentGreen : textDim, true);

        // Row 8: Active AC Car Mod
        char carModLabel[104]{};
        if (actCar != nullptr) {
            const char* locCarName =
                localizedModCarName(actCar->id, actCar->name, static_cast<int>(lang));
            if (actCar->hasPhysics && actCar->bhp > 1.0f && actCar->topSpeedKmh > 1.0f) {
                std::snprintf(carModLabel, sizeof(carModLabel),
                              loc4(lang,
                                   "%s (%.0f马力 %.0fkm/h)",
                                   "%s (%.0f馬力 %.0fkm/h)",
                                   "%s (%.0fhp %.0fkm/h)",
                                   "%s (%.0f馬力 %.0fkm/h)"),
                              locCarName, static_cast<double>(actCar->bhp),
                              static_cast<double>(actCar->topSpeedKmh));
            } else {
                std::snprintf(carModLabel, sizeof(carModLabel), "%s (%s)",
                              locCarName, actCar->donor);
            }
        } else if (carModsN == 0) {
            std::snprintf(carModLabel, sizeof(carModLabel), "%s",
                          loc4(lang, "原版 (SD卡未发现车辆MOD)", "原版 (SD卡未發現車輛MOD)",
                               "STOCK (0 CAR MODS)", "標準 (車両MODなし)"));
        } else {
            std::snprintf(carModLabel, sizeof(carModLabel),
                          loc4(lang, "原版 (共 %d 个车辆MOD可切换)", "原版 (共 %d 個車輛MOD可切換)",
                               "STOCK (%d CAR MODS AVAIL)", "標準 (車両MOD %d 件)"),
                          carModsN);
        }
        drawTtRow(8, loc4(lang, "AC 车辆 MOD (A:图形选车)", "AC 車輛 MOD (A:圖形選車)", "AC CAR MOD (A:GALLERY)", "AC 車両 MOD (A:一覧)"),
                  carModLabel, actCar != nullptr ? accentGreen : textDim, true);

        // Row 9: Active AC Track Mod
        char trkModLabel[104]{};
        if (actTrk != nullptr) {
            const char* locTrkName =
                localizedModTrackName(actTrk->id, actTrk->name, static_cast<int>(lang));
            std::snprintf(trkModLabel, sizeof(trkModLabel), "%s (#%d)",
                          locTrkName, actTrk->donorTrackId);
        } else if (trkModsN == 0) {
            std::snprintf(trkModLabel, sizeof(trkModLabel), "%s",
                          loc4(lang, "原版 (SD卡未发现赛道MOD)", "原版 (SD卡未發現賽道MOD)",
                               "STOCK (0 TRACK MODS)", "標準 (コースMODなし)"));
        } else {
            std::snprintf(trkModLabel, sizeof(trkModLabel),
                          loc4(lang, "原版 (共 %d 个赛道MOD可切换)", "原版 (共 %d 個賽道MOD可切換)",
                               "STOCK (%d TRACK MODS AVAIL)", "標準 (コースMOD %d 件)"),
                          trkModsN);
        }
        drawTtRow(9, loc4(lang, "AC 赛道 MOD (A:图形选图)", "AC 賽道 MOD (A:圖形選圖)", "AC TRACK MOD (A:GALLERY)", "AC コース MOD (A:一覧)"),
                  trkModLabel, actTrk != nullptr ? accentGreen : textDim, true);

        // Row 10: Auto-select active Car Mod's donor car on launch
        drawTtRow(10, loc4(lang, "自动选用激活的 MOD 车辆", "自動選用啟用的 MOD 車輛", "AUTO-PICK ACTIVE MOD CAR", "有効な MOD 車両を自動選択"),
                  s.timeTrialAutoModCar ? loc4(lang, "开启", "開啟", "ON", "オン")
                                        : loc4(lang, "关闭", "關閉", "OFF", "オフ"),
                  s.timeTrialAutoModCar ? accentGreen : textDim, true);

        // Row 11: In-race Telemetry HUD
        drawTtRow(11, loc4(lang, "赛事顶部遥测 HUD", "賽事頂部遙測 HUD", "RACE TELEMETRY HUD", "レース上部テレメトリ HUD"),
                  s.timeTrialHudEnabled
                      ? loc4(lang, "开启 (实测车速/圈速/分段)", "開啟 (實測車速/圈速/分段)",
                             "ON (SPEED/LAP/SECTORS)", "オン (速度/ラップ/区間)")
                      : loc4(lang, "关闭", "關閉", "OFF", "オフ"),
                  s.timeTrialHudEnabled ? accentCyan : textDim, true);

        // Row 12: Current Track PB + Clear action
        char pbBuf[96]{};
        if (hasPb && pbRec.bestLapSec > 1.0) {
            const int msAll = static_cast<int>(pbRec.bestLapSec * 1000.0 + 0.5);
            std::snprintf(pbBuf, sizeof(pbBuf), "%02d:%02d.%03d  (%s)",
                          msAll / 60000, (msAll % 60000) / 1000, msAll % 1000,
                          loc4(lang, "按X清除", "按X清除", "X:CLEAR", "Xで消去"));
        } else {
            std::snprintf(pbBuf, sizeof(pbBuf), "%s",
                          loc4(lang, "暂无最佳圈速 (--:--.---)", "暫無最佳圈速 (--:--.---)",
                               "NO PB YET (--:--.---)", "記録なし (--:--.---)"));
        }
        drawTtRow(12, loc4(lang, "当前组合最佳成绩 (PB)", "目前組合最佳成績 (PB)", "PERSONAL BEST (PB)", "自己ベスト記録 (PB)"),
                  pbBuf, hasPb ? accentGold : textDim, false);

        // Row 13: Rescan SD Mods
        drawTtAction(13,
                     loc4(lang,
                          "重新扫描 SD 卡 mods/cars 与 mods/tracks 目录",
                          "重新掃描 SD 卡 mods/cars 與 mods/tracks 目錄",
                          "RESCAN SD CARD mods/cars & mods/tracks",
                          "SD の mods/cars と mods/tracks を再スキャン"),
                     rgbaPack(28, 44, 72, 236), rgbaPack(44, 82, 134, 248),
                     accentCyan);

        // Row 14: Instant Restart Race
        drawTtAction(14,
                     loc4(lang,
                          "一键重开当前赛事 (Instant Restart)",
                          "一鍵重開目前賽事 (Instant Restart)",
                          "INSTANT RESTART CURRENT RACE",
                          "現在のレースを即時リスタート"),
                     rgbaPack(74, 48, 22, 236), rgbaPack(128, 82, 32, 248),
                     accentOrange);

        // Row 15: Return to Main Menu
        drawTtAction(15,
                     loc4(lang,
                          "返回主菜单 (Return to Main Menu)",
                          "返回主選單 (Return to Main Menu)",
                          "RETURN TO MAIN MENU",
                          "メインメニューへ戻る"),
                     rgbaPack(52, 34, 42, 236), rgbaPack(116, 48, 56, 248),
                     accentRed);

        if (g_ui.statusMsg[0] != '\0') {
            drawTextPx(buf, kPanelW, kPanelH, 20, 498, g_ui.statusMsg, 15,
                       g_ui.statusIsError ? accentRed : accentGreen, shadow);
        } else {
            char infoLine[128]{};
            std::snprintf(infoLine, sizeof(infoLine),
                          loc4(lang,
                               "已发现 %d 条赛道(含昼夜) | 车辆MOD: %d | 赛道MOD: %d | 11种全自定义赛事",
                               "已發現 %d 條賽道(含晝夜) | 車輛MOD: %d | 賽道MOD: %d | 11種全自訂賽事",
                               "Tracks: %d (Day/Night) | Car Mods: %d | Track Mods: %d | 11 Modes",
                               "コース: %d (昼夜対応) | 車両MOD: %d | コースMOD: %d | 全11モード"),
                          tCount, carModsN, trkModsN);
            drawTextPx(buf, kPanelW, kPanelH, 20, 500, infoLine, 14, accentGreen, shadow);
        }
        drawTextPx(buf, kPanelW, kPanelH, 20, 529,
                   loc4(lang,
                        "上下:选行 左右:调 A:启动/图库 X:清PB L/R:切页 B:关",
                        "上下:選行 左右:調 A:啟動/圖庫 X:清PB L/R:切頁 B:關",
                        "U/D:Row L/R:Adj A:Go/Gallery X:ClrPB B:Close",
                        "上下:選択 左右:調 A:開始/一覧 X:消去 B:閉"),
                   14, textDim, shadow);
        drawFooterVersionBadge();
        return;
    }

    // -----------------------------------------------------------------------
    // TAB 5: GBA-STYLE 7-SLOT SAVE MANAGER
    //   Preset A (Full Unlock) + Preset B (Fresh Start) + User Saves 1..5
    // -----------------------------------------------------------------------
    if (tabSaves) {
        const int activeSlot = guestActiveSaveSlot();
        char hdrLine[160]{};
        std::snprintf(hdrLine, sizeof(hdrLine),
                      loc4(lang,
                           "GBA 经典多存档槽位 — 当前使用: [%s]  (老存档自动保留在用户存档1 · 支持另存空槽位)",
                           "GBA 經典多存檔槽位 — 目前使用: [%s]  (舊存檔自動保留在用戶存檔1 · 支援另存空槽位)",
                           "GBA SAVE SLOTS — ACTIVE: [%s]  (Existing save safe in Save 1 · Save/Load/Clear)",
                           "GBA セーブ枠管理 — 使用中: [%s]  (既存セーブは枠1に自動保護・空き枠保存対応)"),
                      gbaSlotShortName(activeSlot, lang));
        drawTextPx(buf, kPanelW, kPanelH, 20, 59, hdrLine, 13, accentGold, shadow);

        constexpr int kStartY = 80;
        constexpr int kStepY = 58;
        constexpr int kCardH = 52;

        if (!g_saveSlotCacheValid) {
            for (int i = 0; i < kSaveSlotRowCount; ++i) {
                const int sid = kGbaSlotOrder[i];
                if (sid >= 0 && sid < kGuestSaveSlotCount) {
                    g_saveSlotCache[sid] = queryGuestSaveSlotInfo(sid);
                }
            }
            g_saveSlotCacheValid = true;
        }

        for (int i = 0; i < kSaveSlotRowCount; ++i) {
            const int slotId = kGbaSlotOrder[i];
            const bool sel = (g_ui.saveSlotRow == i);
            const bool isPreset = gbaSlotIsPreset(slotId);
            const SaveSlotInfo& info = g_saveSlotCache[slotId];
            const int y = kStartY + i * kStepY;

            const bool armedSwitch = sel && g_ui.slotSwitchArmed;
            const bool armedSave = sel && g_ui.slotSaveArmed;
            const bool armedReset = sel && g_ui.slotResetArmed;
            const bool exiting = (g_ui.resetExitCountdown > 0);

            uint32_t cardBg = rowBg;
            if (armedReset) {
                cardBg = rgbaPack(148, 30, 38, 250);
            } else if (armedSwitch || armedSave) {
                cardBg = rgbaPack(146, 82, 18, 250);
            } else if (sel) {
                cardBg = rowSelBg;
            } else if (info.isActive) {
                cardBg = rgbaPack(20, 56, 44, 238);
            } else if (!info.hasData && !isPreset) {
                cardBg = rgbaPack(16, 20, 32, 210);
            }

            uint32_t stripeCol = rgbaPack(86, 102, 128, 210);
            if (info.isActive) {
                stripeCol = accentGreen;
            } else if (slotId == 1) {
                stripeCol = accentGold;
            } else if (slotId == 2) {
                stripeCol = accentCyan;
            } else if (info.hasData) {
                stripeCol = rgbaPack(96, 192, 255, 255);
            }

            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kCardH, cardBg);
            fillRect(buf, kPanelW, kPanelH, 16, y, 6, kCardH,
                     (armedReset ? accentRed : ((armedSwitch || armedSave) ? accentGold : stripeCol)));
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, kCardH,
                       sel ? 2 : 1,
                       sel ? (armedReset ? accentRed : accentGold)
                           : (info.isActive ? accentGreen : rgbaPack(70, 90, 122, 160)));

            // Line 1: Left GBA badge + slot title + right status pill
            drawTextPx(buf, kPanelW, kPanelH, 28, y + 6,
                       gbaSlotBadge(slotId, lang), 15, stripeCol, shadow);
            drawTextPx(buf, kPanelW, kPanelH, 100, y + 6,
                       gbaSlotTitle(slotId, lang), 15,
                       (sel || info.isActive || info.hasData || isPreset) ? textWhite : textDim,
                       shadow);

            char sizeLbl[32]{};
            formatSaveBytesLabel(info.bytes, sizeLbl, sizeof(sizeLbl));
            char statusPill[72]{};
            uint32_t pillCol = textDim;
            if (info.isActive) {
                std::snprintf(statusPill, sizeof(statusPill),
                              loc4(lang, "★ 当前使用中 (%s)", "★ 目前使用中 (%s)",
                                   "* ACTIVE (%s)", "★ 使用中 (%s)"),
                              sizeLbl);
                pillCol = accentGreen;
            } else if (info.hasData) {
                std::snprintf(statusPill, sizeof(statusPill),
                              loc4(lang, "已有存档 (%s)", "已有存檔 (%s)",
                                   "SAVED (%s)", "保存済 (%s)"),
                              sizeLbl);
                pillCol = (slotId == 1) ? accentGold : accentCyan;
            } else if (slotId == 1) {
                std::snprintf(statusPill, sizeof(statusPill), "%s",
                              loc4(lang, "预设就绪 · 满车全解锁", "預設就緒 · 滿車全解鎖",
                                   "READY · FULL PRESET", "準備済 · 全解放"));
                pillCol = accentGold;
            } else if (slotId == 2) {
                std::snprintf(statusPill, sizeof(statusPill), "%s",
                              loc4(lang, "预设就绪 · 全新开荒", "預設就緒 · 全新開荒",
                                   "READY · NEW GAME", "準備済 · 最初から"));
                pillCol = accentCyan;
            } else {
                std::snprintf(statusPill, sizeof(statusPill), "%s",
                              loc4(lang, "[ 空白存档位 ]", "[ 空白存檔位 ]",
                                   "[ EMPTY SLOT ]", "[ 空きスロット ]"));
                pillCol = rgbaPack(136, 150, 174, 220);
            }
            drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 26, y + 7,
                            statusPill, 13, pillCol, shadow);

            // Line 2: Live/saved balance details or confirmation prompt
            char subLine[160]{};
            uint32_t subCol = textDim;
            if (exiting && sel) {
                std::snprintf(subLine, sizeof(subLine), "%s",
                              loc4(lang, "存档切换/重置已就绪 — 正在安全退出，重新打开游戏即生效！",
                                   "存檔切換/重設已就緒 — 正在安全離開，重新開啟遊戲即生效！",
                                   "SLOT ACTION QUEUED — EXITING SAFELY, RELAUNCH TO LOAD!",
                                   "スロット処理予約完了 — 安全に終了します。再起動で適用！"));
                subCol = accentGreen;
            } else if (armedSwitch) {
                std::snprintf(subLine, sizeof(subLine), "%s",
                              loc4(lang, "再按一次 A 确认切换至此存档位！(当前进度自动备份，重启载入)",
                                   "再按一次 A 確認切換至此存檔位！(目前進度自動備份，重啟載入)",
                                   "PRESS A AGAIN TO LOAD THIS SLOT! (Current save auto-backed up)",
                                   "もう一度 A でこの枠へ切替確定！(現在の進行は自動保存)"));
                subCol = accentGold;
            } else if (armedSave) {
                std::snprintf(subLine, sizeof(subLine), "%s",
                              loc4(lang, "该槽位已有存档！再按一次 X 确认将当前进度覆盖存入此位置",
                                   "該槽位已有存檔！再按一次 X 確認將目前進度覆蓋存入此位置",
                                   "SLOT HAS DATA! PRESS X AGAIN TO OVERWRITE WITH CURRENT PROGRESS",
                                   "データあり！もう一度 X で現在の進行を上書き保存します"));
                subCol = accentGold;
            } else if (armedReset) {
                std::snprintf(subLine, sizeof(subLine), "%s",
                              info.isActive
                                  ? loc4(lang, "再按一次 Y 确认重置当前存档位！(旧档自动备份后退出)",
                                         "再按一次 Y 確認重設目前存檔位！(舊檔自動備份後離開)",
                                         "PRESS Y AGAIN TO RESET ACTIVE SLOT! (Auto-backup + exit)",
                                         "もう一度 Y で現在スロットを初期化！(自動退避後終了)")
                                  : loc4(lang, "再按一次 Y 立即清空/恢复此槽位！(无需重启)",
                                         "再按一次 Y 立即清空/恢復此槽位！(無需重啟)",
                                         "PRESS Y AGAIN TO ERASE / RESTORE THIS SLOT IMMEDIATELY!",
                                         "もう一度 Y でこのスロットを即時消去／初期化します！"));
                subCol = textWhite;
            } else if (info.isActive) {
                char rsS[32]{}, gcS[32]{}, msS[32]{};
                currency::formatWithCommas(g_ui.liveRs, rsS, sizeof(rsS));
                currency::formatWithCommas(g_ui.liveGold, gcS, sizeof(gcS));
                currency::formatWithCommas(g_ui.liveMs, msS, sizeof(msS));
                std::snprintf(subLine, sizeof(subLine),
                              loc4(lang, "R$ %s  |  金币 %s  |  M$ %s   (可按上下选空槽按 X 另存)",
                                   "R$ %s  |  金幣 %s  |  M$ %s   (可選空槽按 X 另存)",
                                   "R$ %s | Gold %s | M$ %s  (Select empty slot + X to copy)",
                                   "R$ %s | GC %s | M$ %s  (空き枠で X を押すとコピー保存)"),
                              rsS, gcS, msS);
                subCol = rgbaPack(176, 240, 200, 255);
            } else if (info.hasData && info.hasMeta) {
                char rsS[32]{}, gcS[32]{}, msS[32]{};
                currency::formatWithCommas(info.rs, rsS, sizeof(rsS));
                currency::formatWithCommas(info.gold, gcS, sizeof(gcS));
                currency::formatWithCommas(info.ms, msS, sizeof(msS));
                std::snprintf(subLine, sizeof(subLine),
                              isPreset
                                  ? loc4(lang, "R$ %s  |  金币 %s  |  M$ %s   —  A:读取  Y:恢复出厂预设",
                                         "R$ %s  |  金幣 %s  |  M$ %s   —  A:讀取  Y:恢復出廠預設",
                                         "R$ %s | Gold %s | M$ %s — A:Load  Y:Restore Preset",
                                         "R$ %s | GC %s | M$ %s — A:読込  Y:初期プリセットに戻す")
                                  : loc4(lang, "R$ %s  |  金币 %s  |  M$ %s   —  A:读取  X:覆盖另存  Y:清空",
                                         "R$ %s  |  金幣 %s  |  M$ %s   —  A:讀取  X:覆蓋另存  Y:清空",
                                         "R$ %s | Gold %s | M$ %s — A:Load  X:Save Here  Y:Erase",
                                         "R$ %s | GC %s | M$ %s — A:読込  X:上書き保存  Y:消去"),
                              rsS, gcS, msS);
                subCol = rgbaPack(190, 218, 248, 245);
            } else if (slotId == 1) {
                std::snprintf(subLine, sizeof(subLine), "%s",
                              loc4(lang, "内置全车全赛事满资源存档 (9900万 R$ / 9.9万 金 / 500万 M$) — 按 A 直接载入",
                                   "內建全車全賽事滿資源存檔 (9900萬 R$ / 9.9萬 金 / 500萬 M$) — 按 A 直接載入",
                                   "Built-in all-cars & 99M/99K/5M preset — Press A to load (your save stays safe)",
                                   "内蔵全車・全解放プリセット (99M/99K/5M) — A で切替読込"));
                subCol = rgbaPack(242, 214, 140, 235);
            } else if (slotId == 2) {
                std::snprintf(subLine, sizeof(subLine), "%s",
                              loc4(lang, "纯净 Day-1 线性生涯开荒档 (默认关闭全解锁) — 按 A 载入重温生涯",
                                   "純淨 Day-1 線性生涯開荒檔 (預設關閉全解鎖) — 按 A 載入重溫生涯",
                                   "Clean Day-1 linear career start (Unlock-All OFF) — Press A to start fresh",
                                   "完全新規キャリア開荒用 (全解放オフ) — A で最初からプレイ"));
                subCol = rgbaPack(165, 224, 248, 235);
            } else if (info.hasData) {
                std::snprintf(subLine, sizeof(subLine),
                              loc4(lang, "已有玩家存档 (%s) — 按 A 读取切换  |  按 X 覆盖另存  |  按 Y 清空",
                                   "已有玩家存檔 (%s) — 按 A 讀取切換  |  按 X 覆蓋另存  |  按 Y 清空",
                                   "Saved progress (%s) — A:Load Slot  |  X:Save Here  |  Y:Erase",
                                   "保存済データ (%s) — A:読込切替  |  X:上書き保存  |  Y:消去"),
                              sizeLbl);
                subCol = rgbaPack(190, 218, 248, 245);
            } else {
                std::snprintf(subLine, sizeof(subLine), "%s",
                              loc4(lang, "空白槽位 — 按 X 立即把当前进度存到这里(无需重启)  |  按 A 切换开启新档",
                                   "空白槽位 — 按 X 立即把目前進度存到這裡(無需重啟)  |  按 A 切換開啟新檔",
                                   "Blank slot — Press X to save current progress here instantly | A:New Save",
                                   "空き枠 — X で現在の進行を即時コピー保存  |  A で新規開始"));
                subCol = rgbaPack(148, 164, 192, 220);
            }
            drawTextPx(buf, kPanelW, kPanelH, 100, y + 29, subLine, 13, subCol, shadow);
        }

        if (g_ui.statusMsg[0] != '\0') {
            drawTextPx(buf, kPanelW, kPanelH, 20, 498, g_ui.statusMsg, 15,
                       g_ui.statusIsError ? accentRed : accentGreen, shadow);
        } else {
            drawTextPx(buf, kPanelW, kPanelH, 20, 500,
                       loc4(lang,
                            "上下:选存档槽   A:读取/切换(自动保留当前档)   X:存入当前进度到此槽(即时生效!)",
                            "上下:選存檔槽   A:讀取/切換(自動保留目前檔)   X:存入目前進度到此槽(即時生效!)",
                            "UP/DN:Slot   A:Load/Switch (auto-saves active)   X:Save Current Here (Instant!)",
                            "上下:選択   A:読込/切替(現在枠を自動保存)   X:現在進行を即時コピー保存"),
                       14, accentCyan, shadow);
        }
        drawTextPx(buf, kPanelW, kPanelH, 20, 529,
                   loc4(lang,
                        "Y:清空/恢复预设   L/R:切页   B:关闭",
                        "Y:清空/恢復預設   L/R:切頁   B:關閉",
                        "Y:Erase/Restore  L/R:Tab  B:Close",
                        "Y:消去/復元  L/R:タブ  B:閉じる"),
                   14, textDim, shadow);
        drawFooterVersionBadge();
        return;
    }

    // -----------------------------------------------------------------------
    // TAB 0: CURRENCY EDITOR, REWARD MULTIPLIER, UNLOCK & SAVE MANAGER LINK
    // -----------------------------------------------------------------------
    const int rowY[kCurrencyRowCount] = {60, 103, 146, 189, 230, 273, 316, 360, 408};
    const int rowH[kCurrencyRowCount] = {38, 38, 38, 36, 38, 38, 38, 42, 46};

    auto drawCurrencyRow = [&](int idx, const char* label, uint32_t tagCol,
                               int64_t editVal, int64_t liveVal,
                               const char* stepLabel) {
        const bool sel = (g_ui.selectedRow == idx);
        const int y = rowY[idx];
        const int h = rowH[idx];
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, h,
                 sel ? rowSelBg : rowBg);
        if (sel) {
            fillRect(buf, kPanelW, kPanelH, 16, y, 6, h, accentGold);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, h, 1,
                       accentGold);
        }
        drawTextPx(buf, kPanelW, kPanelH, 32, y + 8, label, 19, tagCol, shadow);

        char numStr[40]{};
        currency::formatWithCommas(editVal, numStr, sizeof(numStr));
        char valBuf[64]{};
        if (sel) {
            std::snprintf(valBuf, sizeof(valBuf), "< %s >", numStr);
        } else {
            std::snprintf(valBuf, sizeof(valBuf), "%s", numStr);
        }
        drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 150, y + 8, valBuf,
                        19, textWhite, shadow);

        if (editVal != liveVal) {
            char diffNum[40]{};
            const int64_t diff = editVal - liveVal;
            currency::formatWithCommas(diff < 0 ? -diff : diff, diffNum,
                                       sizeof(diffNum));
            char diffStr[48]{};
            std::snprintf(diffStr, sizeof(diffStr), "%c%s",
                          diff >= 0 ? '+' : '-', diffNum);
            drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 26, y + 11,
                            diffStr, 14, diff >= 0 ? accentGreen : accentRed,
                            shadow);
        } else {
            char stepStr[32]{};
            std::snprintf(stepStr, sizeof(stepStr),
                          loc4(lang, "步进 %s", "步進 %s", "STEP %s", "単位 %s"), stepLabel);
            drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 26, y + 11,
                            stepStr, 14, sel ? accentGold : textDim, shadow);
        }
    };

    drawCurrencyRow(0, loc4(lang, "R$  现金", "R$  現金", "R$   CASH", "R$  キャッシュ"),
                    textWhite, g_ui.editRs, g_ui.liveRs, kRsStepLabels[g_ui.stepIndex]);
    drawCurrencyRow(1, loc4(lang, "金币 (GC)", "金幣 (GC)", "GOLD (GC)", "ゴールド (GC)"),
                    accentGold, g_ui.editGold, g_ui.liveGold, kGoldStepLabels[g_ui.stepIndex]);
    drawCurrencyRow(2, loc4(lang, "M$  赛车币", "M$  賽車幣", "M$  MOTOR", "M$  モーター"),
                    accentCyan, g_ui.editMs, g_ui.liveMs, kMsStepLabels[g_ui.stepIndex]);

    // Row 3: Reset M$ Daily Cap
    {
        const bool sel = (g_ui.selectedRow == 3);
        const int y = rowY[3];
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[3],
                 sel ? rowSelBg : rowBg);
        if (sel) {
            fillRect(buf, kPanelW, kPanelH, 16, y, 6, rowH[3], accentGold);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[3], 1,
                       accentGold);
        }
        drawTextPx(buf, kPanelW, kPanelH, 32, y + 7,
                   loc4(lang, "重置 M$ 每日获取上限", "重設 M$ 每日取得上限",
                        "RESET M$ DAILY CAP", "M$ 日次獲得上限をリセット"),
                   17, textWhite, shadow);
        drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 28, y + 7,
                        g_ui.resetMsDaily
                            ? loc4(lang, "[ 开启 ]", "[ 開啟 ]", "[ ON  ]", "[ オン ]")
                            : loc4(lang, "[ 关闭 ]", "[ 關閉 ]", "[ OFF ]", "[ オフ ]"),
                        17, g_ui.resetMsDaily ? accentGreen : textDim, shadow);
    }

    // Row 4: Career / Race Reward Multiplier (R$, Gold, M$, Fame/XP)
    {
        const bool sel = (g_ui.selectedRow == 4);
        const int y = rowY[4];
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[4],
                 sel ? rowSelBg : rgbaPack(28, 38, 58, 240));
        if (sel) {
            fillRect(buf, kPanelW, kPanelH, 16, y, 6, rowH[4], accentGold);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[4], 1,
                       accentGold);
        } else {
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[4], 1,
                       rgbaPack(90, 120, 160, 140));
        }
        drawTextPx(buf, kPanelW, kPanelH, 32, y + 8,
                   loc4(lang, "赛事奖励倍率 (R$/金币/M$/声望)",
                        "賽事獎勵倍率 (R$/金幣/M$/聲望)",
                        "REWARD MULTIPLIER (R$/GC/M$/FAME)",
                        "レース報酬倍率 (R$/GC/M$/名声)"),
                   17, accentGold, shadow);
        char multBuf[32]{};
        if (sel) {
            std::snprintf(multBuf, sizeof(multBuf), "< %dx >",
                          s.rewardMultiplier);
        } else {
            std::snprintf(multBuf, sizeof(multBuf), "%dx", s.rewardMultiplier);
        }
        drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 28, y + 7, multBuf,
                        19, s.rewardMultiplier > 1 ? accentGreen : textDim,
                        shadow);
    }

    // Row 5: Full Career / Car / Customisation Unlock Toggle (260815)
    {
        const bool sel = (g_ui.selectedRow == 5);
        const int y = rowY[5];
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[5],
                 sel ? rowSelBg : rgbaPack(36, 30, 56, 240));
        if (sel) {
            fillRect(buf, kPanelW, kPanelH, 16, y, 6, rowH[5], accentGold);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[5], 1,
                       accentGold);
        } else {
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[5], 1,
                       rgbaPack(120, 96, 176, 140));
        }
        drawTextPx(buf, kPanelW, kPanelH, 32, y + 8,
                   loc4(lang, "全解锁模式 (全赛事/全车/PR归零/全涂装)",
                        "全解鎖模式 (全賽事/全車/PR歸零/全塗裝)",
                        "FULL UNLOCK (SERIES/CARS/PR=0/CUSTOM)",
                        "全アンロック (全レース/全車/PR=0/塗装)"),
                   17, accentCyan, shadow);
        const char* valStr =
            s.unlockAllContent
                ? loc4(lang, "开启 (重启生效)", "開啟 (重啟生效)", "ON (REBOOT)", "オン (要再起動)")
                : loc4(lang, "关闭 (线性流程)", "關閉 (線性流程)", "OFF (LINEAR)", "オフ (通常進行)");
        char uBuf[64]{};
        if (sel) {
            std::snprintf(uBuf, sizeof(uBuf), "< %s >", valStr);
        } else {
            std::snprintf(uBuf, sizeof(uBuf), "%s", valStr);
        }
        drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 28, y + 8, uBuf, 17,
                        s.unlockAllContent ? accentGold : textDim, shadow);
    }

    // Row 6: Max Preset
    {
        const bool sel = (g_ui.selectedRow == 6);
        const int y = rowY[6];
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[6],
                 sel ? rowSelBg : rowBg);
        if (sel) {
            fillRect(buf, kPanelW, kPanelH, 16, y, 6, rowH[6], accentGold);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[6], 1,
                       accentGold);
        }
        drawTextPx(buf, kPanelW, kPanelH, 32, y + 8,
                   loc4(lang, "一键拉满预设: 9900万 R$ / 9.9万 金币 / 500万 M$",
                        "一鍵拉滿預設: 9900萬 R$ / 9.9萬 金幣 / 500萬 M$",
                        "PRESET: 99M R$ / 99K GOLD / 5M M$",
                        "最大プリセット: 99M R$ / 99K GC / 5M M$"),
                   17, accentGold, shadow);
    }

    // Row 7: Apply & Save
    {
        const bool sel = (g_ui.selectedRow == 7);
        const int y = rowY[7];
        const uint32_t btnBg = sel ? rgbaPack(30, 145, 76, 250)
                                   : rgbaPack(24, 92, 54, 240);
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[7], btnBg);
        drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[7],
                   sel ? 2 : 1, sel ? accentGold : accentGreen);
        drawTextCenterPx(buf, kPanelW, kPanelH, kPanelW / 2, y + 8,
                         loc4(lang, "应用并立即保存到当前存档", "套用並立即儲存至目前存檔",
                              "APPLY & SAVE TO ACTIVE SLOT", "適用して現在のスロットに保存"),
                         18, textWhite, shadow);
    }

    // Row 8: Direct portal button into GBA 7-Slot Save Manager (Tab 5)
    {
        const bool sel = (g_ui.selectedRow == 8);
        const int y = rowY[8];
        const int activeSlot = guestActiveSaveSlot();
        const uint32_t bg = sel ? rgbaPack(136, 86, 22, 250)
                                : rgbaPack(36, 46, 70, 240);
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[8], bg);
        fillRect(buf, kPanelW, kPanelH, 16, y, 6, rowH[8], accentGold);
        drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[8],
                   sel ? 2 : 1, sel ? accentGold : rgbaPack(180, 146, 68, 190));
        char leftLbl[128]{};
        std::snprintf(leftLbl, sizeof(leftLbl),
                      loc4(lang, "GBA 多存档槽位管理 (当前: %s)",
                           "GBA 多存檔槽位管理 (目前: %s)",
                           "GBA SAVE SLOTS MANAGER (ACTIVE: %s)",
                           "GBA セーブ枠管理 (現在: %s)"),
                      gbaSlotShortName(activeSlot, lang));
        drawTextPx(buf, kPanelW, kPanelH, 32, y + 12, leftLbl, 17, accentGold, shadow);
        drawTextRightPx(buf, kPanelW, kPanelH, kPanelW - 26, y + 13,
                        loc4(lang, "[ 按 A 打开 6:存档槽位 -> ]",
                             "[ 按 A 開啟 6:存檔槽位 -> ]",
                             "[ A: OPEN 6:SAVES -> ]",
                             "[ A: 6:セーブ枠を開く -> ]"),
                        15, sel ? textWhite : accentCyan, shadow);
    }

    // Save-slot quick hint
    drawTextPx(
        buf, kPanelW, kPanelH, 22, 464,
        loc4(lang,
             "提示: 切换到 [6:存档槽位] 可自由切换 全解锁/从零开荒预设 或将进度存入 存档 1~5！",
             "提示: 切換至 [6:存檔槽位] 可自由切換 全解鎖/從零開荒預設 或將進度存入 存檔 1~5！",
             "Tip: Open [6:SAVES] for Full Unlock / Fresh Presets + User Save Slots 1-5!",
             "ヒント: [6:セーブ枠] でプリセット切替や空き枠 1〜5 への即時保存が可能！"),
        14, accentCyan, shadow);

    if (g_ui.statusMsg[0] != '\0') {
        drawTextPx(buf, kPanelW, kPanelH, 20, 498, g_ui.statusMsg, 17,
                   g_ui.statusIsError ? accentRed : accentGreen, shadow);
    } else {
        drawTextPx(
            buf, kPanelW, kPanelH, 20, 500,
            loc4(lang,
                 "上下:选行   左右:调数值/倍率   ZL/ZR:切换步进   X:一键拉满   Y:刷新",
                 "上下:選行   左右:調數值/倍率   ZL/ZR:切換步進   X:一鍵拉滿   Y:重新整理",
                 "UP/DN:Row  LT/RT:Edit  ZL/ZR:Step  X:Max  Y:Refresh",
                 "上下:選択   左右:数値/倍率   ZL/ZR:単位切替   X:最大   Y:更新"),
            15, textDim, shadow);
    }
    drawTextPx(buf, kPanelW, kPanelH, 20, 529,
               loc4(lang,
                    "A:应用保存   L/R:切页   B:关闭",
                    "A:套用儲存   L/R:切頁   B:關閉",
                    "A:Apply  L/R:Tab  B:Close",
                    "A:保存  L/R:タブ  B:閉じる"),
               14, textDim, shadow);
    drawFooterVersionBadge();
}

void paintToastBanner() {
    g_renderLang = currentOverlayLang(switchPlatformSettings());
    g_canvas.assign(static_cast<size_t>(kToastW) * kToastH,
                    rgbaPack(14, 28, 22, 238));
    uint32_t* buf = g_canvas.data();
    drawBorder(buf, kToastW, kToastH, 0, 0, kToastW, kToastH, 2,
               rgbaPack(92, 232, 130, 255));
    drawTextCenterPx(buf, kToastW, kToastH, kToastW / 2, 16, g_ui.toastMsg, 19,
                     rgbaPack(235, 255, 240, 255), rgbaPack(0, 0, 0, 195));
}

bool ensureOverlayGl() {
    if (g_glReady) return true;
    if (g_glAttempted || gfxNullActive()) return false;
    g_glAttempted = true;

    GLint prevProg = 0;
    GLint prevTex = 0;
    GLint prevBuf = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevBuf);

    const GLchar* vsSrc =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUV;\n"
        "varying vec2 vUV;\n"
        "void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const GLchar* fsSrc =
        "precision mediump float;\n"
        "varying vec2 vUV;\n"
        "uniform sampler2D uTex;\n"
        "void main() { gl_FragColor = texture2D(uTex, vUV); }\n";

    const GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    const GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vs, 1, &vsSrc, nullptr);
    glCompileShader(vs);
    glShaderSource(fs, 1, &fsSrc, nullptr);
    glCompileShader(fs);

    g_overlayProg = glCreateProgram();
    glAttachShader(g_overlayProg, vs);
    glAttachShader(g_overlayProg, fs);
    glBindAttribLocation(g_overlayProg, 0, "aPos");
    glBindAttribLocation(g_overlayProg, 1, "aUV");
    glLinkProgram(g_overlayProg);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(g_overlayProg, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(g_overlayProg);
        g_overlayProg = 0;
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevBuf));
        glUseProgram(static_cast<GLuint>(prevProg));
        return false;
    }

    g_overlayUTexLoc = glGetUniformLocation(g_overlayProg, "uTex");

    glGenTextures(2, g_overlayTex);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, g_overlayTex[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g_overlayTexW[i] = 0;
        g_overlayTexH[i] = 0;
    }
    g_overlayTexIdx = 0;

    // Immutable static 3-quad VBO (0..3: Panel 780x560, 4..7: Picker 1160x660,
    // 8..11: Toast 580x56) -> ZERO per-frame glBufferSubData stalls on Mesa!
    const float pHW = static_cast<float>(kPanelW) / 1280.0f;
    const float pHH = static_cast<float>(kPanelH) / 720.0f;
    const float kHW = static_cast<float>(kPickerW) / 1280.0f;
    const float kHH = static_cast<float>(kPickerH) / 720.0f;
    const float tHW = static_cast<float>(kToastW) / 1280.0f;
    const float tHH = static_cast<float>(kToastH) / 720.0f;
    const float tY1 = 0.94f;
    const float tY0 = tY1 - 2.0f * tHH;
    const float kStaticVerts[48] = {
        // Quad 0: Main Panel (verts 0..3)
        -pHW, -pHH, 0.f, 1.f,
         pHW, -pHH, 1.f, 1.f,
        -pHW,  pHH, 0.f, 0.f,
         pHW,  pHH, 1.f, 0.f,
        // Quad 1: Visual Picker (verts 4..7)
        -kHW, -kHH, 0.f, 1.f,
         kHW, -kHH, 1.f, 1.f,
        -kHW,  kHH, 0.f, 0.f,
         kHW,  kHH, 1.f, 0.f,
        // Quad 2: Toast Banner (verts 8..11)
        -tHW,  tY0, 0.f, 1.f,
         tHW,  tY0, 1.f, 1.f,
        -tHW,  tY1, 0.f, 0.f,
         tHW,  tY1, 1.f, 0.f,
    };
    glGenBuffers(1, &g_overlayVbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_overlayVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kStaticVerts), kStaticVerts,
                 GL_STATIC_DRAW);

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevBuf));
    glUseProgram(static_cast<GLuint>(prevProg));

    g_glReady = (g_overlayProg != 0 && g_overlayTex[0] != 0 &&
                 g_overlayTex[1] != 0 && g_overlayVbo != 0);
    return g_glReady;
}

void markMoneyConfigApplied(const char* origText) {
    std::FILE* out = std::fopen(kMoneyConfigPath, "wb");
    if (out == nullptr) return;
    if (origText != nullptr && origText[0] != '\0') {
        const size_t len = std::strlen(origText);
        std::fwrite(origText, 1, len, out);
        if (origText[len - 1] != '\n') {
            std::fputc('\n', out);
        }
    }
    std::fprintf(out, "applied=1\n");
    std::fclose(out);
}

void syncLiveBalancesIntoEditor() {
    CurrencySnapshot snap{};
    if (guestCurrencyReadSnapshot(&snap)) {
        g_ui.liveRs = snap.rs;
        g_ui.liveGold = snap.gold;
        g_ui.liveMs = snap.ms;
        g_ui.editRs = snap.rs;
        g_ui.editGold = snap.gold;
        g_ui.editMs = snap.ms;
        g_ui.resetMsDaily = false;
        g_ui.statusMsg[0] = '\0';
        g_ui.statusIsError = false;
        g_ui.dirty = true;
    }
}

void applyEditorChanges(unsigned long long /*frame*/) {
    const platform::OverlayLanguage lang =
        currentOverlayLang(switchPlatformSettings());
    CurrencySnapshot after{};
    bool saved = false;
    const bool ok = guestCurrencySetBalances(
        g_ui.editRs, g_ui.editGold, g_ui.editMs, g_ui.resetMsDaily,
        &after, &saved);
    if (ok) {
        g_ui.liveRs = after.rs;
        g_ui.liveGold = after.gold;
        g_ui.liveMs = after.ms;
        g_ui.editRs = after.rs;
        g_ui.editGold = after.gold;
        g_ui.editMs = after.ms;
        g_ui.resetMsDaily = false;
        g_ui.statusIsError = false;
        std::snprintf(
            g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
            saved ? loc4(lang, "已应用并保存到存档！", "已套用並儲存至存檔！",
                         "SAVED TO PROFILE!", "適用してセーブに保存しました！")
                  : loc4(lang, "已生效 (等待自动保存)", "已生效 (等待自動儲存)",
                         "APPLIED (AUTOSAVE PENDING)", "適用済 (自動保存待ち)"));
        std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg), "%s",
                      loc4(lang, "货币修改已保存到存档！", "貨幣修改已儲存至存檔！",
                           "MONEY SAVED TO PROFILE!", "通貨をセーブに保存しました！"));
        g_ui.toastFramesRemaining = 180;
    } else {
        g_ui.statusIsError = true;
        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                      loc4(lang, "存档尚未加载就绪", "存檔尚未載入就緒",
                           "PROFILE NOT READY YET", "セーブデータ未読込"));
    }
    g_ui.dirty = true;
}

void processOneShotSdConfig(unsigned long long frame) {
    if (g_ui.configChecked) return;
    std::FILE* f = std::fopen(kMoneyConfigPath, "rb");
    if (f == nullptr) {
        g_ui.configChecked = true;
        return;
    }
    char raw[4096]{};
    const size_t n = std::fread(raw, 1, sizeof(raw) - 1, f);
    std::fclose(f);
    raw[n] = '\0';

    currency::MoneyConfig cfg{};
    currency::parseMoneyConfigText(raw, cfg);

    if (cfg.openOverlay || cfg.overlayFrame > 0) {
        g_ui.autoOpenArmed = true;
        g_ui.autoOpenFrame =
            cfg.overlayFrame > 0 ? cfg.overlayFrame : (frame + 20ULL);
        g_ui.autoOpenTab = cfg.overlayTab;
        g_ui.autoOpenPicker = cfg.overlayPicker;
        g_ui.autoOpenPickerCat = cfg.overlayPickerCat;
        g_ui.autoOpenPickerPage = cfg.overlayPickerPage;
    }
    if (cfg.testCopyToSlot >= 0 && cfg.testCopyToSlot < kGuestSaveSlotCount) {
        g_ui.testCopyToSlot = cfg.testCopyToSlot;
    }

    if (cfg.hasNextPreset) {
        platform::SwitchSettings s = switchPlatformSettings();
        if (std::strcmp(cfg.nextPreset, "stock") == 0 ||
            std::strcmp(cfg.nextPreset, "off") == 0) {
            platform::applyStockVisualsPreset(s);
        } else if (std::strcmp(cfg.nextPreset, "wet") == 0 ||
                   std::strcmp(cfg.nextPreset, "showcase") == 0) {
            platform::applyNextWetShowcasePreset(s);
        } else {
            platform::applyNextVisualsPreset(s);
        }
        updateSwitchPlatformSettings(s, false);
        appendGuestBootLine(kMoneyLogPath, "next-preset-applied", frame, 1,
                            cfg.nextPreset);
    }

    if (cfg.hasSmokeEffect) {
        platform::SwitchSettings s = switchPlatformSettings();
        s.smokeLevel = platform::parseSmokeLevel(cfg.smokeEffect);
        updateSwitchPlatformSettings(s, false);
        reloadGuestParticlesLive(s.smokeLevel, frame);
    }

    if (cfg.applied || !cfg.hasAnyEdit()) {
        g_ui.configChecked = true;
        return;
    }

    CurrencySnapshot before{};
    if (!guestCurrencyReadSnapshot(&before)) {
        // Profile not ready yet; retry next frame.
        return;
    }
    g_ui.configChecked = true;

    const int64_t targetRs =
        cfg.hasRs ? currency::computeTargetBalance(before.rs, cfg.rsValue,
                                                   cfg.rsDelta, currency::kMaxRs)
                  : before.rs;
    const int64_t targetGold =
        cfg.hasGold ? currency::computeTargetBalance(before.gold, cfg.goldValue,
                                                     cfg.goldDelta,
                                                     currency::kMaxGold)
                    : before.gold;
    const int64_t targetMs =
        cfg.hasMs ? currency::computeTargetBalance(before.ms, cfg.msValue,
                                                   cfg.msDelta, currency::kMaxMs)
                  : before.ms;

    CurrencySnapshot after{};
    bool saved = false;
    if (guestCurrencySetBalances(targetRs, targetGold, targetMs,
                                 cfg.resetMsDaily, &after, &saved)) {
        markMoneyConfigApplied(raw);
        const platform::OverlayLanguage lang =
            currentOverlayLang(switchPlatformSettings());
        std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg), "%s",
                      loc4(lang,
                           "RR3 货币配置已生效并保存！",
                           "RR3 貨幣設定已生效並儲存！",
                           "RR3 MONEY UPDATED & SAVED!",
                           "RR3 通貨設定を適用・保存しました！"));
        g_ui.toastFramesRemaining = 240;
        g_ui.dirty = true;
    }
}

void pumpRewardMultiplier(unsigned long long frame) {
    if (g_ui.open) {
        return;
    }
    if (frame < g_reward.lastPollFrame + 15ULL) {
        return;
    }
    g_reward.lastPollFrame = frame;

    uintptr_t bias = 0, profile = 0, rsAcct = 0, goldAcct = 0, msAcct = 0;
    if (!resolveCurrencyAccounts(&bias, &profile, &rsAcct, &goldAcct, &msAcct)) {
        return;
    }
    auto getBal = reinterpret_cast<CurrencyGetBalanceFn>(
        bias + kCurrencyGetBalanceElfVa);
    auto getFame = reinterpret_cast<DriverLevelGetFameFn>(
        bias + kDriverLevelGetFameElfVa);

    const int64_t curRs = getBal(reinterpret_cast<const uint8_t*>(rsAcct) + 8);
    const int64_t curGold =
        getBal(reinterpret_cast<const uint8_t*>(goldAcct) + 8);
    const int64_t curMs = getBal(reinterpret_cast<const uint8_t*>(msAcct) + 8);
    const uintptr_t driverLevel = profile + kProfileDriverLevelOff;
    const bool hasDriverLevel = isWritableRange(driverLevel, 0x60);
    const int64_t curFame =
        hasDriverLevel
            ? static_cast<int64_t>(getFame(reinterpret_cast<void*>(driverLevel)))
            : g_reward.lastFame;

    if (!g_reward.baselineReady) {
        if (g_reward.stableSamples == 0) {
            g_reward.lastRs = curRs;
            g_reward.lastGold = curGold;
            g_reward.lastMs = curMs;
            g_reward.lastFame = curFame;
            g_reward.stableSamples = 1;
            return;
        }
        if (curRs == g_reward.lastRs && curGold == g_reward.lastGold &&
            curMs == g_reward.lastMs && curFame == g_reward.lastFame) {
            g_reward.stableSamples = 2;
            g_reward.baselineReady = true;
        } else {
            g_reward.lastRs = curRs;
            g_reward.lastGold = curGold;
            g_reward.lastMs = curMs;
            g_reward.lastFame = curFame;
        }
        return;
    }

    const platform::SwitchSettings& s = switchPlatformSettings();
    const int mult = platform::normalizeRewardMultiplier(s.rewardMultiplier);
    if (mult <= 1) {
        g_reward.lastRs = curRs;
        g_reward.lastGold = curGold;
        g_reward.lastMs = curMs;
        g_reward.lastFame = curFame;
        return;
    }

    const int64_t dRs = curRs - g_reward.lastRs;
    const int64_t dGold = curGold - g_reward.lastGold;
    const int64_t dMs = curMs - g_reward.lastMs;
    const int64_t dFame = hasDriverLevel ? (curFame - g_reward.lastFame) : 0;

    const int64_t bonusRs = currency::computeRewardBonus(
        dRs, mult, 2000000LL, currency::kMaxRs - curRs);
    const int64_t bonusGold = currency::computeRewardBonus(
        dGold, mult, 2000LL, currency::kMaxGold - curGold);
    const int64_t bonusMs = currency::computeRewardBonus(
        dMs, mult, 500000LL, currency::kMaxMs - curMs);
    const int64_t bonusFame =
        currency::computeRewardBonus(dFame, mult, 500000LL, 20000000LL);

    if (bonusRs <= 0 && bonusGold <= 0 && bonusMs <= 0 && bonusFame <= 0) {
        g_reward.lastRs = curRs;
        g_reward.lastGold = curGold;
        g_reward.lastMs = curMs;
        g_reward.lastFame = curFame;
        return;
    }

    auto addFn = reinterpret_cast<CurrencyAccountAddFn>(
        bias + kCurrencyAccountAddElfVa);
    auto addFameFn = reinterpret_cast<DriverLevelAddFameFn>(
        bias + kDriverLevelAddFameElfVa);

    if (bonusRs > 0) {
        volatile CurrencyAddResult r =
            addFn(reinterpret_cast<void*>(rsAcct), bonusRs, 0, 3);
        (void)r;
    }
    if (bonusGold > 0) {
        volatile CurrencyAddResult r =
            addFn(reinterpret_cast<void*>(goldAcct), bonusGold, 0, 3);
        (void)r;
    }
    if (bonusMs > 0) {
        volatile CurrencyAddResult r =
            addFn(reinterpret_cast<void*>(msAcct), bonusMs, 0, 3);
        (void)r;
    }
    if (bonusFame > 0 && hasDriverLevel) {
        addFameFn(reinterpret_cast<void*>(driverLevel),
                  static_cast<int32_t>(bonusFame));
    }

    markProfileDirtyOnly(bias);
    syncRewardBaselineFromCurrent(bias, profile, rsAcct, goldAcct, msAcct);

    // Format a concise localized toast summarizing the multiplied reward.
    const platform::OverlayLanguage lang = currentOverlayLang(s);
    char msg[160]{};
    int pos = std::snprintf(msg, sizeof(msg),
                            loc4(lang, "奖励 %dx:", "獎勵 %dx:", "REWARD %dx:", "報酬 %dx:"),
                            mult);
    auto appendPart = [&](const char* unit, int64_t totalGain) {
        if (totalGain <= 0 || pos <= 0 ||
            static_cast<size_t>(pos) + 24 >= sizeof(msg)) {
            return;
        }
        char nbuf[32]{};
        currency::formatWithCommas(totalGain, nbuf, sizeof(nbuf));
        pos += std::snprintf(msg + pos, sizeof(msg) - static_cast<size_t>(pos),
                             " +%s%s", nbuf, unit);
    };
    appendPart(" R$", bonusRs > 0 ? dRs + bonusRs : 0);
    appendPart(loc4(lang, " 金币", " 金幣", " GC", " GC"),
               bonusGold > 0 ? dGold + bonusGold : 0);
    appendPart(" M$", bonusMs > 0 ? dMs + bonusMs : 0);
    appendPart(loc4(lang, " 声望", " 聲望", " XP", " 名声"),
               bonusFame > 0 ? dFame + bonusFame : 0);

    std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg), "%s", msg);
    g_ui.toastFramesRemaining = 210;
    g_ui.dirty = true;

    char diag[256];
    std::snprintf(diag, sizeof(diag),
                  "mult=%dx bonus_rs=%lld bonus_gold=%lld bonus_ms=%lld "
                  "bonus_fame=%lld",
                  mult, static_cast<long long>(bonusRs),
                  static_cast<long long>(bonusGold),
                  static_cast<long long>(bonusMs),
                  static_cast<long long>(bonusFame));
    appendGuestBootLine(kMoneyLogPath, "reward-mult-applied", frame,
                        static_cast<unsigned long long>(mult), diag);
}

}  // namespace

bool guestCurrencyReadSnapshot(CurrencySnapshot* out) {
    if (out != nullptr) {
        *out = CurrencySnapshot{};
    }
    uintptr_t bias = 0, profile = 0, rsAcct = 0, goldAcct = 0, msAcct = 0;
    if (!resolveCurrencyAccounts(&bias, &profile, &rsAcct, &goldAcct,
                                 &msAcct)) {
        return false;
    }
    auto getBal = reinterpret_cast<CurrencyGetBalanceFn>(
        bias + kCurrencyGetBalanceElfVa);
    const int64_t rs = getBal(reinterpret_cast<const uint8_t*>(rsAcct) + 8);
    const int64_t gold = getBal(reinterpret_cast<const uint8_t*>(goldAcct) + 8);
    const int64_t ms = getBal(reinterpret_cast<const uint8_t*>(msAcct) + 8);
    if (out != nullptr) {
        out->valid = true;
        out->rs = rs;
        out->gold = gold;
        out->ms = ms;
        out->profile = profile;
        out->acctRs = rsAcct;
        out->acctGold = goldAcct;
        out->acctMs = msAcct;
    }
    return true;
}

bool guestCurrencySetBalances(int64_t targetRs, int64_t targetGold,
                              int64_t targetMs, bool resetMsDaily,
                              CurrencySnapshot* afterOut, bool* savedOut) {
    if (savedOut != nullptr) {
        *savedOut = false;
    }
    uintptr_t bias = 0, profile = 0, rsAcct = 0, goldAcct = 0, msAcct = 0;
    if (!resolveCurrencyAccounts(&bias, &profile, &rsAcct, &goldAcct,
                                 &msAcct)) {
        return false;
    }

    auto getBal = reinterpret_cast<CurrencyGetBalanceFn>(
        bias + kCurrencyGetBalanceElfVa);
    auto addFn = reinterpret_cast<CurrencyAccountAddFn>(
        bias + kCurrencyAccountAddElfVa);
    auto subFn = reinterpret_cast<CurrencyAccountSubFn>(
        bias + kCurrencyAccountSubElfVa);
    auto resetDailyFn = reinterpret_cast<CurrencyAccountResetDailyFn>(
        bias + kCurrencyAccountResetDailyElfVa);

    const int64_t beforeRs =
        getBal(reinterpret_cast<const uint8_t*>(rsAcct) + 8);
    const int64_t beforeGold =
        getBal(reinterpret_cast<const uint8_t*>(goldAcct) + 8);
    const int64_t beforeMs =
        getBal(reinterpret_cast<const uint8_t*>(msAcct) + 8);

    const int64_t clampedRs =
        currency::clampBalance(targetRs, currency::kMaxRs);
    const int64_t clampedGold =
        currency::clampBalance(targetGold, currency::kMaxGold);
    const int64_t clampedMs =
        currency::clampBalance(targetMs, currency::kMaxMs);

    auto applyOne = [&](uintptr_t acct, int64_t cur, int64_t want) {
        if (want > cur) {
            volatile CurrencyAddResult res =
                addFn(reinterpret_cast<void*>(acct), want - cur, 0, 3);
            (void)res;
        } else if (want < cur) {
            subFn(reinterpret_cast<void*>(acct), cur - want, 0);
        }
    };

    if (resetMsDaily) {
        resetDailyFn(reinterpret_cast<void*>(msAcct), 0);
    }
    applyOne(rsAcct, beforeRs, clampedRs);
    applyOne(goldAcct, beforeGold, clampedGold);
    applyOne(msAcct, beforeMs, clampedMs);

    const bool saved = commitProfileSaveNow(bias);
    syncRewardBaselineFromCurrent(bias, profile, rsAcct, goldAcct, msAcct);

    const int64_t afterRs =
        getBal(reinterpret_cast<const uint8_t*>(rsAcct) + 8);
    const int64_t afterGold =
        getBal(reinterpret_cast<const uint8_t*>(goldAcct) + 8);
    const int64_t afterMs =
        getBal(reinterpret_cast<const uint8_t*>(msAcct) + 8);
    if (saved) {
        writeActiveSaveSlotMeta(guestActiveSaveSlot(), afterRs, afterGold, afterMs);
    }

    if (afterOut != nullptr) {
        afterOut->valid = true;
        afterOut->rs = afterRs;
        afterOut->gold = afterGold;
        afterOut->ms = afterMs;
        afterOut->profile = profile;
        afterOut->acctRs = rsAcct;
        afterOut->acctGold = goldAcct;
        afterOut->acctMs = msAcct;
    }
    if (savedOut != nullptr) {
        *savedOut = saved;
    }

    char diag[384];
    std::snprintf(diag, sizeof(diag),
                  "before=rs:%lld,gold:%lld,ms:%lld "
                  "target=rs:%lld,gold:%lld,ms:%lld "
                  "after=rs:%lld,gold:%lld,ms:%lld reset_daily=%d saved=%d",
                  static_cast<long long>(beforeRs),
                  static_cast<long long>(beforeGold),
                  static_cast<long long>(beforeMs),
                  static_cast<long long>(clampedRs),
                  static_cast<long long>(clampedGold),
                  static_cast<long long>(clampedMs),
                  static_cast<long long>(afterRs),
                  static_cast<long long>(afterGold),
                  static_cast<long long>(afterMs),
                  resetMsDaily ? 1 : 0, saved ? 1 : 0);
    appendGuestBootLine(kMoneyLogPath, "money-edit-applied", 0,
                        saved ? 1ULL : 0ULL, diag);
    flushGuestBootLog(kMoneyLogPath);
    return true;
}

bool guestMoneyOverlayOpen() {
    return g_ui.open;
}

bool guestMoneyPickerOpen() {
    return g_ui.open && g_ui.pickerMode != PickerMode::None;
}

bool pumpGuestMoneyEditor(unsigned long long frame, void* padOpaque,
                          bool liveMenuReady, bool overlayToggleReady) {
    ensureMemberNameHookInstalled();
    if (g_ui.resetExitCountdown > 0) {
        switchPlatformSetDeferredSave(false);
        switchPlatformFlushDeferredSave();
        --g_ui.resetExitCountdown;
        if (g_ui.resetExitCountdown == 0) {
            requestSwitchPlatformExit();
        }
        return true;
    }
    // Keep SD settings writes debounced while the interactive overlay is open,
    // and flush immediately as soon as the overlay closes or goes idle (~0.4s)!
    if (!g_ui.open) {
        switchPlatformSetDeferredSave(false);
        switchPlatformFlushDeferredSave();
        g_ui.settingsFlushCountdown = 0;
    } else {
        switchPlatformSetDeferredSave(true);
        if (g_ui.settingsFlushCountdown > 0) {
            --g_ui.settingsFlushCountdown;
            if (g_ui.settingsFlushCountdown == 0) {
                switchPlatformFlushDeferredSave();
            }
        }
    }
    const bool interactiveReady = liveMenuReady || overlayToggleReady;
    if (interactiveReady) {
        syncGuestManualTransmission(
            switchPlatformSettings().manualTransmission, frame);
    }
    if (liveMenuReady) {
        // v0.88.0: Live weather/surface particle environment sync (DryTarmac / WetRain / RallyGravel / RallyDirt).
        // Never synchronously reload mtParticleSystem mid-race just because a wheel grazed
        // a tarmac circuit's gravel trap (prevents 9x Silverstone F1 mid-race hitches!).
        // Only reload on sustained weather transitions (45+ frames) or rally-track /
        // sustained 5-second loose-surface driving with 300-frame hysteresis + 600-frame cooldown.
        {
            static int s_lastParticleEnv = -1;
            static int s_pendingEnv = -1;
            static unsigned s_pendingEnvFrames = 0;
            static unsigned long long s_lastParticleEnvFrame = 0;
            const TimeTrialLiveState& ttNow = timeTrialLiveState();
            if (!ttNow.inRaceScene) {
                s_lastParticleEnv = -1;
                s_pendingEnv = -1;
                s_pendingEnvFrames = 0;
            } else if (!g_ui.open) {
                const platform::SwitchSettings& swNow = switchPlatformSettings();
                const InstalledModInfo* activeTrk = modManagerActiveTrack();
                const bool onRallyTrack =
                    (activeTrk != nullptr && activeTrk->isRally);
                const int liveSurf = timeTrialLiveSurfaceType();
                const int effW = weatherEffectiveMode();
                int wantEnv = 0;
                if (onRallyTrack && liveSurf == 2) wantEnv = 3;
                else if (onRallyTrack && liveSurf == 1) wantEnv = 2;
                else if (effW == 4 || effW == 5 ||
                         swNow.weatherMode == platform::WeatherMode::Rain ||
                         swNow.weatherMode == platform::WeatherMode::Thunderstorm) {
                    wantEnv = 1;
                }
                if (s_lastParticleEnv < 0) {
                    s_lastParticleEnv = wantEnv;
                    s_pendingEnv = wantEnv;
                    s_pendingEnvFrames = 0;
                } else if (wantEnv == s_lastParticleEnv) {
                    s_pendingEnv = wantEnv;
                    s_pendingEnvFrames = 0;
                } else {
                    if (wantEnv != s_pendingEnv) {
                        s_pendingEnv = wantEnv;
                        s_pendingEnvFrames = 1;
                    } else if (s_pendingEnvFrames < 600u) {
                        ++s_pendingEnvFrames;
                    }
                    const unsigned requiredStable =
                        (wantEnv == 1 || s_lastParticleEnv == 1) ? 45u : 240u;
                    if (s_pendingEnvFrames >= requiredStable &&
                        frame >= s_lastParticleEnvFrame + 600ULL) {
                        if (reloadGuestParticlesLive(swNow.smokeLevel, frame)) {
                            s_lastParticleEnv = wantEnv;
                            s_lastParticleEnvFrame = frame;
                            s_pendingEnvFrames = 0;
                        }
                    }
                }
            }
        }
        processOneShotSdConfig(frame);
        pumpRewardMultiplier(frame);
        {
            char recToast[160]{};
            if (serviceSwitchRecordingOnFrame(
                    frame, recToast, sizeof(recToast),
                    currentOverlayLang(switchPlatformSettings()))) {
                std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg), "%s",
                              recToast);
                g_ui.toastFramesRemaining = 240;
                if (g_ui.open && g_ui.activeTab == 1) {
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                                  recToast);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                }
            }
            if (g_ui.open && g_ui.activeTab == 1 && (frame % 30ULL) == 0ULL &&
                getSwitchRecordingStatus().sdActive) {
                g_ui.dirty = true;  // Tick live REC elapsed timer
            }
        }
        static bool s_loggedInitialSnap = false;
        if (!s_loggedInitialSnap) {
            CurrencySnapshot initSnap{};
            if (guestCurrencyReadSnapshot(&initSnap)) {
                s_loggedInitialSnap = true;
                char diag[192];
                std::snprintf(diag, sizeof(diag),
                              "frame=%llu rs=%lld gold=%lld ms=%lld slot=%d",
                              frame, static_cast<long long>(initSnap.rs),
                              static_cast<long long>(initSnap.gold),
                              static_cast<long long>(initSnap.ms),
                              guestActiveSaveSlot());
                appendGuestBootLine(kMoneyLogPath, "money-initial-balance",
                                    frame, 0, diag);
                // Slot 1 (Full-Unlock Preset) runtime auto-seeding:
                // Even without a bundled romfs:/save_templates/slot1_full/doc,
                // ensure Slot 1 ALWAYS enforces unlockAllContent=true and seeds
                // 99M R$ / 99K Gold / 5M M$ on fresh rookie balances!
                if (guestActiveSaveSlot() == 1) {
                    platform::SwitchSettings sw = switchPlatformSettings();
                    if (!sw.unlockAllContent) {
                        sw.unlockAllContent = true;
                        updateSwitchPlatformSettings(sw, true);
                    }
                    if (initSnap.rs < 5000000LL && initSnap.gold < 1000LL &&
                        initSnap.ms < 1000000LL) {
                        CurrencySnapshot seeded{};
                        bool savedOk = false;
                        if (guestCurrencySetBalances(99999999LL, 99999LL, 5000000LL,
                                                     true, &seeded, &savedOk)) {
                            writeActiveSaveSlotMeta(1, seeded.rs, seeded.gold, seeded.ms);
                            appendGuestBootLine(kMoneyLogPath, "slot1-full-unlock-seeded",
                                                frame, savedOk ? 1ULL : 0ULL,
                                                "rs=99999999 gold=99999 ms=5000000");
                        }
                    }
                }
                flushGuestBootLog(kMoneyLogPath);
            }
        }
        if (g_ui.autoOpenArmed && frame >= g_ui.autoOpenFrame) {
            g_ui.autoOpenArmed = false;
            g_ui.open = true;
            g_ui.targetSaveSlot = guestActiveSaveSlot();
            g_ui.saveSlotRow = gbaSlotRowForId(guestActiveSaveSlot());
            g_ui.slotSwitchArmed = false;
            g_ui.slotSaveArmed = false;
            g_ui.slotResetArmed = false;
            g_ui.activeTab = g_ui.autoOpenTab;
            syncLiveBalancesIntoEditor();
            if (g_ui.testCopyToSlot >= 0 && g_ui.testCopyToSlot < kGuestSaveSlotCount &&
                g_ui.testCopyToSlot != guestActiveSaveSlot()) {
                uintptr_t fb = 0, fp = 0, fr = 0, fg = 0, fm = 0;
                if (resolveCurrencyAccounts(&fb, &fp, &fr, &fg, &fm)) {
                    commitProfileSaveNow(fb);
                }
                const SaveSlotCopyReport crep = copyActiveSaveToSlot(
                    g_ui.testCopyToSlot, g_ui.liveRs, g_ui.liveGold, g_ui.liveMs);
                if (crep.ok) {
                    g_ui.saveSlotRow = gbaSlotRowForId(g_ui.testCopyToSlot);
                }
                g_ui.testCopyToSlot = -1;
            }
            if (g_ui.autoOpenPicker == 1) {
                g_ui.activeTab = 4;
                openVisualPicker(PickerMode::Cars, g_ui.autoOpenPickerCat,
                                 g_ui.autoOpenPickerPage);
            } else if (g_ui.autoOpenPicker == 2) {
                g_ui.activeTab = 4;
                openVisualPicker(PickerMode::Tracks, g_ui.autoOpenPickerCat,
                                 g_ui.autoOpenPickerPage);
            } else if (g_ui.autoOpenPicker == 3) {
                g_ui.activeTab = 4;
                openVisualPicker(PickerMode::Tracks, 5,
                                 g_ui.autoOpenPickerPage);
            }
            const char* tabName =
                g_ui.pickerMode == PickerMode::Cars
                    ? "source=config picker=cars"
                    : (g_ui.pickerMode == PickerMode::Tracks
                           ? "source=config picker=tracks"
                           : (g_ui.activeTab == 5
                                  ? "source=config tab=saves"
                                  : (g_ui.activeTab == 4
                                         ? "source=config tab=race"
                                         : (g_ui.activeTab == 3
                                                ? "source=config tab=next"
                                                : (g_ui.activeTab == 2
                                                       ? "source=config tab=controls"
                                                       : (g_ui.activeTab == 1 ? "source=config tab=switch"
                                                                              : "source=config tab=currency"))))));
            appendGuestBootLine(kMoneyLogPath, "money-overlay-open", frame, 1,
                                tabName);
            flushGuestBootLog(kMoneyLogPath);
        }
    }

    if (padOpaque == nullptr) {
        return g_ui.open;
    }
    auto* pad = static_cast<PadState*>(padOpaque);
    const uint64_t held = padGetButtons(pad);
    const uint64_t pressed = held & ~g_ui.prevButtons;
    g_ui.prevButtons = held;

    // L + R + Minus toggles the overlay (plus SL + SR + Minus/Plus for single
    // Joy-Con Wheel users who don't have both L and R on one Joy-Con).
    constexpr uint64_t kToggleCombo =
        HidNpadButton_L | HidNpadButton_R | HidNpadButton_Minus;
    const bool stdCombo = (held & kToggleCombo) == kToggleCombo &&
                          (held & HidNpadButton_Plus) == 0;
    const u32 styleSet = padGetStyleSet(pad);
    const bool singleJoyCon =
        (styleSet & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight)) != 0 ||
        switchPlatformSettings().joyconWheelMode;
    const bool wheelCombo =
        singleJoyCon &&
        (held & HidNpadButton_AnySL) != 0 &&
        (held & HidNpadButton_AnySR) != 0 &&
        (held & (HidNpadButton_Minus | HidNpadButton_Plus)) != 0;
    const bool comboHeld = stdCombo || wheelCombo;

    if (comboHeld && !g_ui.comboWasHeld && interactiveReady) {
        g_ui.open = !g_ui.open;
        g_ui.resetSaveArmed = false;
        g_ui.slotSwitchArmed = false;
        g_ui.slotSaveArmed = false;
        g_ui.slotResetArmed = false;
        g_ui.targetSaveSlot = guestActiveSaveSlot();
        g_ui.saveSlotRow = gbaSlotRowForId(guestActiveSaveSlot());
        g_ui.capturingKeyRow = -1;
        g_ui.captureWaitRelease = false;
        if (g_ui.open) {
            invalidateSaveSlotCache();
            syncLiveBalancesIntoEditor();
            appendGuestBootLine(kMoneyLogPath, "money-overlay-open", frame, 0,
                                wheelCombo ? "source=wheel-combo"
                                           : "source=combo");
        } else {
            closeVisualPicker();
            switchPlatformSetDeferredSave(false);
            switchPlatformFlushDeferredSave();
            appendGuestBootLine(kMoneyLogPath, "money-overlay-close", frame, 0,
                                "source=combo");
        }
        g_ui.dirty = true;
    }
    g_ui.comboWasHeld = comboHeld;

    if (!g_ui.open) {
        return false;
    }

    // Any active button input resets the 24-frame (~0.4s) settings save debounce
    // so rapid Left/Right slider taps never stall the main thread on FAT32 I/O!
    if (pressed != 0 || held != 0) {
        g_ui.settingsFlushCountdown = 24;
    }

    const platform::OverlayLanguage lang =
        currentOverlayLang(switchPlatformSettings());
    const char* onTxt = loc4(lang, "开启", "開啟", "ON", "オン");
    const char* offTxt = loc4(lang, "关闭", "關閉", "OFF", "オフ");

    // Handle live interactive button capture in Tab 2 first (keybind rows 17..23).
    if (g_ui.activeTab == 2 && g_ui.capturingKeyRow >= kControlsKeyRowFirst &&
        g_ui.capturingKeyRow <= kControlsKeyRowLast) {
        if (g_ui.captureWaitRelease) {
            if ((held & HidNpadButton_A) == 0) {
                g_ui.captureWaitRelease = false;
            }
            return true;
        }
        if ((pressed & HidNpadButton_Minus) != 0) {
            g_ui.capturingKeyRow = -1;
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          loc4(lang, "已取消录制按键", "已取消錄製按鍵",
                               "KEY CAPTURE CANCELLED", "キー登録をキャンセル"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
            return true;
        }
        const platform::SwitchBindButton captured =
            captureButtonFromMask(pressed);
        if (captured != platform::SwitchBindButton::None) {
            platform::SwitchSettings s = switchPlatformSettings();
            keyFieldForRow(s, g_ui.capturingKeyRow) = captured;
            updateSwitchPlatformSettings(s, true);
            std::snprintf(
                g_ui.statusMsg, sizeof(g_ui.statusMsg),
                loc4(lang, "已绑定为 [ %s ] (已自动保存)", "已綁定為 [ %s ] (已自動儲存)",
                     "BOUND TO [ %s ] (SAVED)", "[ %s ] に割り当てました (保存済)"),
                platform::switchBindButtonDisplayName(captured, lang));
            g_ui.statusIsError = false;
            g_ui.capturingKeyRow = -1;
            g_ui.dirty = true;
        }
        return true;
    }

    // Read analog stick as digital directions for convenient navigation.
    const HidAnalogStickState ls = padGetStickPos(pad, 0);
    const bool upNow = (held & HidNpadButton_Up) != 0 || ls.y > 16000;
    const bool downNow = (held & HidNpadButton_Down) != 0 || ls.y < -16000;
    const bool leftNow = (held & HidNpadButton_Left) != 0 || ls.x < -16000;
    const bool rightNow = (held & HidNpadButton_Right) != 0 || ls.x > 16000;

    const int dirV = upNow ? -1 : (downNow ? 1 : 0);
    const int dirH = leftNow ? -1 : (rightNow ? 1 : 0);

    bool stepV = false;
    if (dirV == 0) {
        g_ui.repeatDirV = 0;
        g_ui.repeatFramesV = 0;
    } else if (dirV != g_ui.repeatDirV) {
        g_ui.repeatDirV = dirV;
        g_ui.repeatFramesV = 0;
        stepV = true;
    } else {
        ++g_ui.repeatFramesV;
        if (g_ui.repeatFramesV >= 18 && ((g_ui.repeatFramesV - 18) % 6) == 0) {
            stepV = true;
        }
    }

    bool stepH = false;
    if (dirH == 0) {
        g_ui.repeatDirH = 0;
        g_ui.repeatFramesH = 0;
    } else if (dirH != g_ui.repeatDirH) {
        g_ui.repeatDirH = dirH;
        g_ui.repeatFramesH = 0;
        stepH = true;
    } else {
        ++g_ui.repeatFramesH;
        if (g_ui.repeatFramesH >= 18 && ((g_ui.repeatFramesH - 18) % 4) == 0) {
            stepH = true;
        }
    }

    // -----------------------------------------------------------------------
    // v0.43.0 FULL-SCREEN MODAL VISUAL CAR & TRACK PICKER INPUT
    // -----------------------------------------------------------------------
    if (g_ui.pickerMode != PickerMode::None) {
        if ((held & HidNpadButton_Minus) == 0) {
            const bool prevCat =
                (pressed & (HidNpadButton_L | HidNpadButton_AnySL)) != 0;
            const bool nextCat =
                (pressed & (HidNpadButton_R | HidNpadButton_AnySR)) != 0;
            if (prevCat && !nextCat) {
                g_ui.pickerCat = (g_ui.pickerCat + kPickerCatCount - 1) % kPickerCatCount;
                g_ui.pickerCursor = 0;
                rebuildPickerItems(true);
                g_ui.dirty = true;
            } else if (nextCat && !prevCat) {
                g_ui.pickerCat = (g_ui.pickerCat + 1) % kPickerCatCount;
                g_ui.pickerCursor = 0;
                rebuildPickerItems(true);
                g_ui.dirty = true;
            }
        }
        const int total = static_cast<int>(g_pickerItems.size());
        if (total > 0) {
            if (stepH) {
                g_ui.pickerCursor = (g_ui.pickerCursor + dirH + total) % total;
                g_ui.dirty = true;
            }
            if (stepV) {
                int next = g_ui.pickerCursor + dirV * kPickerCols;
                if (next < 0) {
                    const int col = g_ui.pickerCursor % kPickerCols;
                    const int lastRow = (total - 1) / kPickerCols;
                    next = lastRow * kPickerCols + col;
                    if (next >= total) next = total - 1;
                } else if (next >= total) {
                    const int col = g_ui.pickerCursor % kPickerCols;
                    next = col < total ? col : 0;
                }
                g_ui.pickerCursor = next;
                g_ui.dirty = true;
            }
            if ((pressed & HidNpadButton_ZL) != 0) {
                const int curPage = g_ui.pickerCursor / kPickerPerPage;
                const int totalPages = (total + kPickerPerPage - 1) / kPickerPerPage;
                const int prevPage = (curPage + totalPages - 1) % totalPages;
                g_ui.pickerCursor = prevPage * kPickerPerPage;
                g_ui.dirty = true;
            }
            if ((pressed & HidNpadButton_ZR) != 0) {
                const int curPage = g_ui.pickerCursor / kPickerPerPage;
                const int totalPages = (total + kPickerPerPage - 1) / kPickerPerPage;
                const int nextPage = (curPage + 1) % totalPages;
                g_ui.pickerCursor = nextPage * kPickerPerPage;
                g_ui.dirty = true;
            }
        }
        if ((pressed & HidNpadButton_X) != 0) {
            char editQ[64]{};
            std::snprintf(editQ, sizeof(editQ), "%s", g_ui.pickerSearch);
            if (promptSwitchTextInput(
                    g_ui.pickerMode == PickerMode::Cars
                        ? loc4(lang, "搜索车辆关键词 (留空清除)", "搜尋車輛關鍵字 (留空清除)",
                               "Search Cars (empty to clear)", "車両検索キーワード (空で解除)")
                        : loc4(lang, "搜索赛道关键词 (留空清除)", "搜尋賽道關鍵字 (留空清除)",
                               "Search Tracks (empty to clear)", "コース検索キーワード (空で解除)"),
                    g_ui.pickerMode == PickerMode::Cars
                        ? loc4(lang, "如: xiaomi / miku / gt3 / porsche",
                               "如: xiaomi / miku / gt3 / porsche",
                               "e.g. xiaomi / miku / gt3 / porsche",
                               "例: xiaomi / miku / gt3 / porsche")
                        : loc4(lang, "如: shanghai / nords / spa / night",
                               "如: shanghai / nords / spa / night",
                               "e.g. shanghai / nords / spa / night",
                               "例: shanghai / nords / spa / night"),
                    editQ, sizeof(editQ), 48)) {
                std::snprintf(g_ui.pickerSearch, sizeof(g_ui.pickerSearch), "%s", editQ);
                g_ui.pickerCursor = 0;
                rebuildPickerItems(false);
                g_ui.dirty = true;
            }
        }
        if ((pressed & HidNpadButton_Minus) != 0 && (held & (HidNpadButton_L | HidNpadButton_R)) == 0 &&
            g_ui.pickerSearch[0] != '\0') {
            g_ui.pickerSearch[0] = '\0';
            g_ui.pickerCursor = 0;
            rebuildPickerItems(true);
            g_ui.dirty = true;
        }
        if ((pressed & HidNpadButton_A) != 0 && total > 0) {
            equipSelectedPickerItem(false, frame);
            return true;
        }
        if ((pressed & HidNpadButton_Y) != 0 && total > 0) {
            equipSelectedPickerItem(true, frame);
            return true;
        }
        if ((pressed & HidNpadButton_B) != 0) {
            closeVisualPicker();
            return true;
        }
        return true;
    }

    // L/R (or SL/SR on single Joy-Con Wheel) cycles through tabs 0 <-> 1 <-> 2 <-> 3 <-> 4 <-> 5.
    if ((held & HidNpadButton_Minus) == 0) {
        const bool prevTab =
            (pressed & (HidNpadButton_L | HidNpadButton_AnySL)) != 0;
        const bool nextTab =
            (pressed & (HidNpadButton_R | HidNpadButton_AnySR)) != 0;
            if (prevTab && !nextTab) {
                switchPlatformFlushDeferredSave();
                g_ui.activeTab = (g_ui.activeTab + kTabCount - 1) % kTabCount;
                g_ui.resetSaveArmed = false;
                g_ui.slotSwitchArmed = false;
                g_ui.slotSaveArmed = false;
                g_ui.slotResetArmed = false;
                if (g_ui.activeTab == 5) {
                    invalidateSaveSlotCache();
                    syncLiveBalancesIntoEditor();
                    g_ui.saveSlotRow = gbaSlotRowForId(guestActiveSaveSlot());
                }
                g_ui.statusMsg[0] = '\0';
                g_ui.dirty = true;
            } else if (nextTab && !prevTab) {
                switchPlatformFlushDeferredSave();
                g_ui.activeTab = (g_ui.activeTab + 1) % kTabCount;
                g_ui.resetSaveArmed = false;
                g_ui.slotSwitchArmed = false;
                g_ui.slotSaveArmed = false;
                g_ui.slotResetArmed = false;
                if (g_ui.activeTab == 5) {
                    invalidateSaveSlotCache();
                    syncLiveBalancesIntoEditor();
                    g_ui.saveSlotRow = gbaSlotRowForId(guestActiveSaveSlot());
                }
                g_ui.statusMsg[0] = '\0';
                g_ui.dirty = true;
            }
    }

    // -----------------------------------------------------------------------
    // TAB 5 INPUT: GBA-STYLE 7-SLOT SAVE MANAGER
    // -----------------------------------------------------------------------
    if (g_ui.activeTab == 5) {
        if (stepV) {
            g_ui.saveSlotRow =
                (g_ui.saveSlotRow + dirV + kSaveSlotRowCount) % kSaveSlotRowCount;
            g_ui.slotSwitchArmed = false;
            g_ui.slotSaveArmed = false;
            g_ui.slotResetArmed = false;
            g_ui.statusMsg[0] = '\0';
            g_ui.dirty = true;
        }

        const int activeSlot = guestActiveSaveSlot();
        const int targetSlot = kGbaSlotOrder[g_ui.saveSlotRow];
        const bool isPreset = gbaSlotIsPreset(targetSlot);

        auto flushLiveSave = [&]() {
            uintptr_t fb = 0, fp = 0, fr = 0, fg = 0, fm = 0;
            if (resolveCurrencyAccounts(&fb, &fp, &fr, &fg, &fm)) {
                commitProfileSaveNow(fb);
            }
            writeActiveSaveSlotMeta(activeSlot, g_ui.liveRs, g_ui.liveGold, g_ui.liveMs);
        };

        // A: Load / Switch to Selected Slot (auto-backups current active slot!)
        if ((pressed & HidNpadButton_A) != 0) {
            g_ui.slotSaveArmed = false;
            g_ui.slotResetArmed = false;
            if (targetSlot == activeSlot) {
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "当前正在使用 [%s]，请上下选择其他槽位",
                                   "目前正在使用 [%s]，請上下選擇其他槽位",
                                   "ALREADY ON [%s] — PICK ANOTHER SLOT",
                                   "現在 [%s] を使用中です — 他の枠を選択してください"),
                              gbaSlotShortName(activeSlot, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (!g_ui.slotSwitchArmed) {
                g_ui.slotSwitchArmed = true;
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "再按 A 确认切换至 [%s]！(当前进度将自动保存)",
                                   "再按 A 確認切換至 [%s]！(目前進度將自動儲存)",
                                   "PRESS A AGAIN TO LOAD [%s] (AUTO-SAVES CURRENT)",
                                   "もう一度 A で [%s] へ切替確定！(現在枠は自動保存)"),
                              gbaSlotShortName(targetSlot, lang));
                g_ui.statusIsError = true;
                g_ui.dirty = true;
            } else {
                flushLiveSave();
                platform::SwitchSettings s = switchPlatformSettings();
                if (targetSlot == 1) {
                    s.unlockAllContent = true;
                    updateSwitchPlatformSettings(s, true);
                } else if (targetSlot == 2) {
                    s.unlockAllContent = false;
                    updateSwitchPlatformSettings(s, true);
                }
                const SaveSlotSwitchReport rep =
                    requestGuestSaveSlotSwitch(targetSlot, false);
                g_ui.slotSwitchArmed = false;
                g_ui.resetExitCountdown = 75;
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "已预约切换至 [%s] — 即将安全退出，重启即载入！",
                                   "已預約切換至 [%s] — 即將安全離開，重啟即載入！",
                                   "QUEUED [%s] — EXITING SAFELY, RELAUNCH TO LOAD!",
                                   "[%s] への切替を予約しました — 再起動で読込！"),
                              gbaSlotShortName(rep.targetSlot, lang));
                g_ui.statusIsError = !rep.ok;
                g_ui.dirty = true;
            }
        }

        // X: Save / Copy Current Live Progress INTO Selected User Slot (INSTANT, NO REBOOT!)
        if ((pressed & HidNpadButton_X) != 0) {
            g_ui.slotSwitchArmed = false;
            g_ui.slotResetArmed = false;
            if (isPreset) {
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang, "预设槽位受保护，请选择 [存档 1~5] 来保存当前进度！",
                                   "預設槽位受保護，請選擇 [存檔 1~5] 來儲存目前進度！",
                                   "PRESET SLOTS ARE PROTECTED — PICK USER SAVES 1-5!",
                                   "プリセット枠は保護されています — 枠 1〜5 を選択してください"));
                g_ui.statusIsError = true;
                g_ui.dirty = true;
            } else if (targetSlot == activeSlot) {
                flushLiveSave();
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "已立即将当前进度保存到 [%s]！",
                                   "已立即將目前進度儲存至 [%s]！",
                                   "SAVED CURRENT PROGRESS TO [%s]!",
                                   "現在の進行を [%s] に即時保存しました！"),
                              gbaSlotShortName(activeSlot, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else {
                const bool hasExisting = guestSaveSlotHasData(targetSlot);
                if (hasExisting && !g_ui.slotSaveArmed) {
                    g_ui.slotSaveArmed = true;
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "[%s] 已有进度！再按一次 X 确认覆盖保存",
                                       "[%s] 已有進度！再按一次 X 確認覆蓋儲存",
                                       "[%s] HAS DATA! PRESS X AGAIN TO OVERWRITE",
                                       "[%s] に既存データあり！もう一度 X で上書き保存"),
                                  gbaSlotShortName(targetSlot, lang));
                    g_ui.statusIsError = true;
                    g_ui.dirty = true;
                } else {
                    flushLiveSave();
                    const SaveSlotCopyReport rep = copyActiveSaveToSlot(
                        targetSlot, g_ui.liveRs, g_ui.liveGold, g_ui.liveMs);
                    g_ui.slotSaveArmed = false;
                    invalidateSaveSlotCache();
                    if (rep.ok) {
                        char szLbl[32]{};
                        formatSaveBytesLabel(rep.bytes, szLbl, sizeof(szLbl));
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      loc4(lang, "已立即将当前进度存入 [%s] (%s · 无需重启！)",
                                           "已立即將目前進度存入 [%s] (%s · 無需重啟！)",
                                           "SAVED PROGRESS INTO [%s] (%s · INSTANT!)",
                                           "[%s] へ即時コピー保存完了 (%s · 再起動不要！)"),
                                      gbaSlotShortName(targetSlot, lang), szLbl);
                        g_ui.statusIsError = false;
                    } else {
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                                      loc4(lang, "保存失败：当前槽位尚无有效存档文件",
                                           "儲存失敗：目前槽位尚無有效存檔檔案",
                                           "SAVE FAILED: NO ACTIVE SAVE PAYLOAD FOUND",
                                           "保存失敗: 有効なセーブデータが見つかりません"));
                        g_ui.statusIsError = true;
                    }
                    g_ui.dirty = true;
                }
            }
        }

        // Y: Erase Inactive User Slot / Restore Factory Preset (Instant for inactive, clean exit for active)
        if ((pressed & HidNpadButton_Y) != 0) {
            g_ui.slotSwitchArmed = false;
            g_ui.slotSaveArmed = false;
            if (!g_ui.slotResetArmed) {
                g_ui.slotResetArmed = true;
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              isPreset
                                  ? loc4(lang, "再按一次 Y 确认恢复 [%s] 为出厂预设！",
                                         "再按一次 Y 確認恢復 [%s] 為出廠預設！",
                                         "PRESS Y AGAIN TO RESTORE [%s] TO FACTORY PRESET!",
                                         "もう一度 Y で [%s] を初期プリセットへ復元！")
                                  : loc4(lang, "再按一次 Y 确认清空 [%s]！(当前档会自动备份)",
                                         "再按一次 Y 確認清空 [%s]！(目前檔會自動備份)",
                                         "PRESS Y AGAIN TO ERASE [%s]!",
                                         "もう一度 Y で [%s] を消去確定！"),
                              gbaSlotShortName(targetSlot, lang));
                g_ui.statusIsError = true;
                g_ui.dirty = true;
            } else {
                g_ui.slotResetArmed = false;
                if (targetSlot != activeSlot) {
                    eraseInactiveSaveSlot(targetSlot);
                    invalidateSaveSlotCache();
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  isPreset
                                      ? loc4(lang, "已恢复 [%s] 为出厂预设状态！(无需重启)",
                                             "已恢復 [%s] 為出廠預設狀態！(無需重啟)",
                                             "RESTORED [%s] TO FACTORY PRESET!",
                                             "[%s] を初期プリセットへ復元しました！")
                                      : loc4(lang, "已清空 [%s] 为空白存档位！(无需重启)",
                                             "已清空 [%s] 為空白存檔位！(無需重啟)",
                                             "ERASED [%s] — NOW EMPTY!",
                                             "[%s] を消去して空き枠にしました！"),
                                  gbaSlotShortName(targetSlot, lang));
                    g_ui.statusIsError = false;
                } else {
                    platform::SwitchSettings s = switchPlatformSettings();
                    if (isPreset) {
                        s.unlockAllContent = (activeSlot == 1);
                        updateSwitchPlatformSettings(s, true);
                    }
                    const SaveSlotSwitchReport rep =
                        requestGuestSaveSlotSwitch(activeSlot, true);
                    g_ui.resetExitCountdown = 75;
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "[%s] 重置已就绪 — 即将安全退出，重启即生效！",
                                       "[%s] 重設已就緒 — 即將安全離開，重啟即生效！",
                                       "[%s] RESET QUEUED — EXITING, RELAUNCH!",
                                       "[%s] 初期化予約完了 — 再起動で適用！"),
                                  gbaSlotShortName(rep.targetSlot, lang));
                    g_ui.statusIsError = !rep.ok;
                }
                g_ui.dirty = true;
            }
        }

        if ((pressed & HidNpadButton_B) != 0) {
            g_ui.open = false;
            g_ui.slotSwitchArmed = false;
            g_ui.slotSaveArmed = false;
            g_ui.slotResetArmed = false;
            g_ui.dirty = true;
            appendGuestBootLine(kMoneyLogPath, "money-overlay-close", frame, 0,
                                "source=B tab=saves");
        }
        return true;
    }

    // -----------------------------------------------------------------------
    // TAB 4 INPUT: FULL CUSTOM RACE (11 MODES), DRAFTING, OPPONENTS & AC MODS
    // -----------------------------------------------------------------------
    if (g_ui.activeTab == 4) {
        if (stepV) {
            g_ui.ttRow = (g_ui.ttRow + dirV + kTimeTrialRowCount) % kTimeTrialRowCount;
            g_ui.statusMsg[0] = '\0';
            g_ui.dirty = true;
        }
        platform::SwitchSettings s = switchPlatformSettings();
        const int adjustDir = stepH ? dirH : (((pressed & HidNpadButton_A) != 0) ? 1 : 0);
        const int fastJump = ((pressed & HidNpadButton_ZR) != 0)
                                 ? 10
                                 : (((pressed & HidNpadButton_ZL) != 0) ? -10 : 0);
        const int quickDelta = (fastJump != 0) ? fastJump : (stepH ? dirH : 0);

        auto cycleList = [](int cur, const int* vals, int count, int dir) -> int {
            int idx = 0;
            int bestD = 999999;
            for (int i = 0; i < count; ++i) {
                int d = cur - vals[i];
                if (d < 0) d = -d;
                if (d < bestD) { bestD = d; idx = i; }
            }
            return vals[(idx + dir + count) % count];
        };

        if (g_ui.ttRow == 0 && (pressed & HidNpadButton_A) != 0) {
            customRaceRequestLaunch(s.timeTrialTrackId, s.customRaceMode,
                                    s.customRaceLaps, s.customRaceOpponents,
                                    s.customRaceGridPos, s.timeTrialAutoModCar,
                                    s.customRaceDrafting, s.customRaceOpponentPreset,
                                    s.customRaceOpponentIds);
            g_ui.open = false;
            g_ui.dirty = true;
            std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg),
                          loc4(lang, "正在启动: %s...", "正在啟動: %s...",
                               "LAUNCHING: %s...", "開始中: %s..."),
                          customRaceModeLabel(s.customRaceMode, lang));
            g_ui.toastFramesRemaining = 150;
            return true;
        } else if (g_ui.ttRow == 1 && adjustDir != 0) {
            s.customRaceMode = (s.customRaceMode + adjustDir + platform::kCustomRaceModeCount) %
                               platform::kCustomRaceModeCount;
            s.timeTrialContinuous = (s.customRaceMode == 0);
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          loc4(lang, "赛事模式: %s", "賽事模式: %s",
                               "RACE MODE: %s", "レースモード: %s"),
                          customRaceModeLabel(s.customRaceMode, lang));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 2) {
            if ((pressed & HidNpadButton_A) != 0) {
                openVisualPicker(PickerMode::Tracks,
                                 modManagerActiveTrackIndex() >= 0 ? 0 : 5);
                return true;
            } else if (quickDelta != 0) {
                const int tCount = timeTrialTrackCount();
                if (tCount > 0) {
                    const int cur = timeTrialFindTrackIndex(s.timeTrialTrackId);
                    const int nextIdx = ((((cur >= 0 ? cur : 0) + quickDelta) % tCount) + tCount) % tCount;
                    const TimeTrialTrackEntry* te = timeTrialTrackAt(nextIdx);
                    if (te != nullptr) {
                        s.timeTrialTrackId = te->trackId;
                        updateSwitchPlatformSettings(s, true);
                        char locName[96]{};
                        if (te->isModOverride) {
                            std::snprintf(locName, sizeof(locName), "%s", te->name);
                        } else {
                            formatLocalizedStockTrackName(te->rawVenue, te->rawVariant, te->name,
                                                          static_cast<int>(lang), locName, sizeof(locName));
                        }
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      loc4(lang, "已选赛道: [#%d] %s", "已選賽道: [#%d] %s",
                                           "TRACK: [#%d] %s", "コース: [#%d] %s"),
                                      te->trackId, locName);
                        g_ui.statusIsError = false;
                        g_ui.dirty = true;
                    }
                }
            }
        } else if (g_ui.ttRow == 3 && adjustDir != 0) {
            static constexpr int kLapOpts[] = {1, 2, 3, 5, 8, 10, 15, 20};
            s.customRaceLaps = cycleList(s.customRaceLaps, kLapOpts, 8, adjustDir);
            if (s.customRaceMode == 0 || s.customRaceMode == 1) s.customRaceMode = 2;
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          loc4(lang, "赛事圈数已设为: %d 圈", "賽事圈數已設為: %d 圈",
                               "RACE LAPS: %d", "周回数: %d 周"),
                          s.customRaceLaps);
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 4 && adjustDir != 0) {
            static constexpr int kOppOpts[] = {0, 1, 3, 5, 7, 11, 15, 19, 21};
            s.customRaceOpponents = cycleList(s.customRaceOpponents, kOppOpts, 9, adjustDir);
            if ((s.customRaceMode == 0 || s.customRaceMode == 1) && s.customRaceOpponents > 0) {
                s.customRaceMode = 2;
            }
            if (s.customRaceGridPos > s.customRaceOpponents + 1) {
                s.customRaceGridPos = s.customRaceOpponents + 1;
            }
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          loc4(lang, "AI 对手数量: %d 台 (共 %d 车)",
                               "AI 對手數量: %d 台 (共 %d 車)",
                               "AI OPPONENTS: %d (%d GRID)",
                               "AI 対戦車: %d 台 (計 %d 台)"),
                          s.customRaceOpponents, s.customRaceOpponents + 1);
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 5 && adjustDir != 0) {
            if (s.customRaceMode == 0 || s.customRaceMode == 1) s.customRaceMode = 2;
            const int maxGrid = (s.customRaceOpponents < 1 ? 1 : s.customRaceOpponents) + 1;
            int curG = (s.customRaceGridPos <= 0 || s.customRaceGridPos > maxGrid)
                           ? maxGrid : s.customRaceGridPos;
            curG = ((curG - 1 + adjustDir + maxGrid) % maxGrid) + 1;
            s.customRaceGridPos = curG;
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          loc4(lang, "发车顺位已设为: 第 P%d / %d 位",
                               "起跑順位已設為: 第 P%d / %d 位",
                               "STARTING GRID: P%d / %d",
                               "スタート順位: P%d / %d"),
                          curG, maxGrid);
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 6) {
            if (s.customRaceOpponentPreset == 4 && (pressed & HidNpadButton_A) != 0) {
                char editIds[128]{};
                std::snprintf(editIds, sizeof(editIds), "%s", s.customRaceOpponentIds);
                if (promptSwitchTextInput(
                        loc4(lang, "自定义对手车辆 ID (逗号分隔)", "自訂對手車輛 ID (逗號分隔)",
                             "Custom Opponent Car IDs (CSV)", "対戦車種 ID (カンマ区切り)"),
                        loc4(lang, "示例: 609,155,156,6,2", "範例: 609,155,156,6,2",
                             "Example: 609,155,156,6,2", "例: 609,155,156,6,2"),
                        editIds, sizeof(editIds), 96)) {
                    if (editIds[0] != '\0') {
                        std::snprintf(s.customRaceOpponentIds, sizeof(s.customRaceOpponentIds), "%s", editIds);
                        updateSwitchPlatformSettings(s, true);
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      loc4(lang, "自定义对手 ID 已保存: %s",
                                           "自訂對手 ID 已儲存: %s",
                                           "OPPONENT IDS SAVED: %s",
                                           "対戦車種 ID を保存: %s"),
                                      s.customRaceOpponentIds);
                        g_ui.statusIsError = false;
                        g_ui.dirty = true;
                    }
                }
            } else if (adjustDir != 0) {
                s.customRaceOpponentPreset =
                    (s.customRaceOpponentPreset + adjustDir + platform::kCustomOpponentPresetCount) %
                    platform::kCustomOpponentPresetCount;
                updateSwitchPlatformSettings(s, true);
                char oBuf[96]{};
                customOpponentPresetLabel(s.customRaceOpponentPreset, s.customRaceOpponentIds,
                                          lang, oBuf, sizeof(oBuf));
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "对手车辆阵容: %s", "對手車輛陣容: %s",
                                   "OPPONENT CARS: %s", "対戦車種: %s"),
                              oBuf);
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            }
        } else if (g_ui.ttRow == 7 && adjustDir != 0) {
            s.customRaceDrafting = !s.customRaceDrafting;
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          s.customRaceDrafting
                              ? loc4(lang, "尾流加速已开启 (自定义赛事全模式支持尾流吸尾！)",
                                     "尾流加速已開啟 (自訂賽事全模式支援尾流吸尾！)",
                                     "DRAFTING / SLIPSTREAM: ON (ALL MODES!)",
                                     "スリップストリーム: オン (全モード対応！)")
                              : loc4(lang, "尾流加速已关闭 (恢复原版默认)",
                                     "尾流加速已關閉 (恢復原版預設)",
                                     "DRAFTING / SLIPSTREAM: OFF (STOCK)",
                                     "スリップストリーム: オフ (標準)"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 8) {
            const int qd = (fastJump != 0) ? fastJump : (stepH ? dirH : 0);
            if ((pressed & HidNpadButton_A) != 0) {
                openVisualPicker(PickerMode::Cars, 0);
                return true;
            } else if (qd != 0) {
                const int n = modManagerCarCount();
                if (n > 0) {
                    const int cur = modManagerActiveCarIndex();
                    const int total = n + 1;
                    const int pos = ((((cur + 1) + qd) % total) + total) % total;
                    modManagerSetActiveCarIndex(pos - 1, true);
                    const InstalledModInfo* m = modManagerActiveCar();
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  m != nullptr
                                      ? loc4(lang, "已激活车辆MOD: %s (按A打开图形选车)",
                                             "已啟用車輛MOD: %s (按A開啟圖形選車)",
                                             "CAR MOD ACTIVE: %s (A:Gallery)",
                                             "車両MOD有効: %s (Aで一覧)")
                                      : loc4(lang, "已恢复原版车辆 (无车辆MOD)",
                                             "已恢復原版車輛 (無車輛MOD)",
                                             "CAR MOD: STOCK",
                                             "車両MOD: 標準 (オフ)"),
                                  m != nullptr ? localizedModCarName(m->id, m->name, static_cast<int>(lang)) : "");
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else {
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                                  loc4(lang, "SD卡 mods/cars/ 目录为空", "SD卡 mods/cars/ 目錄為空",
                                       "NO CAR MODS IN mods/cars/", "mods/cars/ に車両MODなし"));
                    g_ui.statusIsError = true;
                    g_ui.dirty = true;
                }
            }
        } else if (g_ui.ttRow == 9) {
            const int qd = (fastJump != 0) ? fastJump : (stepH ? dirH : 0);
            if ((pressed & HidNpadButton_A) != 0) {
                openVisualPicker(PickerMode::Tracks, 0);
                return true;
            } else if (qd != 0) {
                const int n = modManagerTrackCount();
                if (n > 0) {
                    const int cur = modManagerActiveTrackIndex();
                    const int total = n + 1;
                    const int pos = ((((cur + 1) + qd) % total) + total) % total;
                    modManagerSetActiveTrackIndex(pos - 1, true);
                    timeTrialRefreshTrackCatalog();
                    const InstalledModInfo* m = modManagerActiveTrack();
                    if (m != nullptr && m->donorTrackId >= 0) {
                        s = switchPlatformSettings();
                        s.timeTrialTrackId = m->donorTrackId;
                        updateSwitchPlatformSettings(s, true);
                    }
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  m != nullptr
                                      ? loc4(lang, "已激活赛道MOD: %s (按A打开图形选图)",
                                             "已啟用賽道MOD: %s (按A開啟圖形選圖)",
                                             "TRACK MOD ACTIVE: %s (A:Gallery)",
                                             "コースMOD有効: %s (Aで一覧)")
                                      : loc4(lang, "已恢复原版赛道 (无赛道MOD)",
                                             "已恢復原版賽道 (無賽道MOD)",
                                             "TRACK MOD: STOCK",
                                             "コースMOD: 標準 (オフ)"),
                                  m != nullptr ? localizedModTrackName(m->id, m->name, static_cast<int>(lang)) : "");
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else {
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                                  loc4(lang, "SD卡 mods/tracks/ 目录为空", "SD卡 mods/tracks/ 目錄為空",
                                       "NO TRACK MODS IN mods/tracks/", "mods/tracks/ にコースMODなし"));
                    g_ui.statusIsError = true;
                    g_ui.dirty = true;
                }
            }
        } else if (g_ui.ttRow == 10 && adjustDir != 0) {
            s.timeTrialAutoModCar = !s.timeTrialAutoModCar;
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          s.timeTrialAutoModCar
                              ? loc4(lang, "启动赛事时将自动选用当前激活的 MOD 车辆",
                                     "啟動賽事時將自動選用目前啟用的 MOD 車輛",
                                     "AUTO-PICK MOD CAR: ON",
                                     "MOD 車両の自動選択: オン")
                              : loc4(lang, "启动赛事时使用车库当前所选车辆",
                                     "啟動賽事時使用車庫目前所選車輛",
                                     "AUTO-PICK MOD CAR: OFF (USE GARAGE CAR)",
                                     "MOD 車両の自動選択: オフ (ガレージ車両使用)"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 11 && adjustDir != 0) {
            s.timeTrialHudEnabled = !s.timeTrialHudEnabled;
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          s.timeTrialHudEnabled
                              ? loc4(lang, "赛事顶部遥测 HUD 已开启", "賽事頂部遙測 HUD 已開啟",
                                     "RACE TELEMETRY HUD: ON", "テレメトリ HUD: オン")
                              : loc4(lang, "赛事顶部遥测 HUD 已关闭", "賽事頂部遙測 HUD 已關閉",
                                     "RACE TELEMETRY HUD: OFF", "テレメトリ HUD: オフ"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 12 && ((pressed & HidNpadButton_X) != 0 || (pressed & HidNpadButton_A) != 0)) {
            timeTrialClearBestForCurrent(s.timeTrialTrackId);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          loc4(lang, "已清除当前赛道/车辆组合的最佳成绩 (PB)",
                               "已清除目前賽道/車輛組合的最佳成績 (PB)",
                               "CLEARED PERSONAL BEST FOR CURRENT COMBO",
                               "現在のコース/車両の自己ベスト (PB) を消去"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 13 && (pressed & HidNpadButton_A) != 0) {
            modManagerRescan();
            timeTrialRefreshTrackCatalog();
            clearPickerThumbCache();
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          loc4(lang, "扫描完成: %d 个车辆MOD, %d 个赛道MOD",
                               "掃描完成: %d 個車輛MOD, %d 個賽道MOD",
                               "RESCAN DONE: %d CAR MODS, %d TRACK MODS",
                               "再スキャン完了: 車両MOD %d 件, コースMOD %d 件"),
                          modManagerCarCount(), modManagerTrackCount());
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.ttRow == 14 && (pressed & HidNpadButton_A) != 0) {
            timeTrialRequestRestart();
            g_ui.open = false;
            g_ui.dirty = true;
            std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg), "%s",
                          loc4(lang, "正在一键重开当前赛事...", "正在一鍵重開目前賽事...",
                               "RESTARTING CURRENT RACE...", "レースをリスタート中..."));
            g_ui.toastFramesRemaining = 120;
            return true;
        } else if (g_ui.ttRow == 15 && (pressed & HidNpadButton_A) != 0) {
            timeTrialRequestReturnToMenu();
            g_ui.open = false;
            g_ui.dirty = true;
            std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg), "%s",
                          loc4(lang, "正在返回主菜单...", "正在返回主選單...",
                               "RETURNING TO MAIN MENU...", "メインメニューへ戻ります..."));
            g_ui.toastFramesRemaining = 120;
            return true;
        }
        if ((pressed & HidNpadButton_B) != 0) {
            g_ui.open = false;
            g_ui.dirty = true;
            appendGuestBootLine(kMoneyLogPath, "money-overlay-close", frame, 0,
                                "source=B tab=timetrial");
        }
        return true;
    }

    // -----------------------------------------------------------------------
    // TAB 3 INPUT: REAL RACING NEXT VISUAL STUDIO & PSEUDO-RT SHADERS
    // -----------------------------------------------------------------------
    if (g_ui.activeTab == 3) {
        if (stepV) {
            g_ui.nextRow =
                (g_ui.nextRow + dirV + kNextRowCount) % kNextRowCount;
            g_ui.statusMsg[0] = '\0';
            g_ui.dirty = true;
        }
        const int adjustDir =
            stepH ? dirH : (((pressed & HidNpadButton_A) != 0) ? 1 : 0);
        if (adjustDir != 0) {
            platform::SwitchSettings s = switchPlatformSettings();
            if (g_ui.nextRow == 0) {
                const int next =
                    (static_cast<int>(s.nextStyle) + adjustDir + 4) % 4;
                s.nextStyle = static_cast<platform::NextLookStyle>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "Next 色彩风格: %s (实时生效)",
                                   "Next 色彩風格: %s (即時生效)",
                                   "NEXT STYLE: %s (LIVE)",
                                   "Next ルック: %s (即時反映)"),
                              nextStyleLabel(s.nextStyle, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 1) {
                const int next =
                    (static_cast<int>(s.acesToneMap) + adjustDir + 3) % 3;
                s.acesToneMap = static_cast<platform::AcesToneMapLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "ACES 电影色调映射: %s (实时生效)",
                                   "ACES 電影色調映射: %s (即時生效)",
                                   "ACES TONE MAP: %s (LIVE)",
                                   "ACES トーンマップ: %s (即時反映)"),
                              acesLabel(s.acesToneMap, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 2) {
                const int next =
                    (static_cast<int>(s.bloomLevel) + adjustDir + 4) % 4;
                s.bloomLevel = static_cast<platform::BloomLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "物理高光泛光: %s (实时生效)",
                                   "物理高光泛光: %s (即時生效)",
                                   "HDR BLOOM: %s (LIVE)",
                                   "HDR ブルーム: %s (即時反映)"),
                              bloomLabel(s.bloomLevel, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 3) {
                const int next =
                    (static_cast<int>(s.clearcoatLevel) + adjustDir + 3) % 3;
                s.clearcoatLevel = static_cast<platform::ClearcoatLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "车漆伪光追清漆: %s (实时着色器生效)",
                                   "車漆偽光追清漆: %s (即時著色器生效)",
                                   "CLEARCOAT (P-RT): %s (LIVE)",
                                   "クリアコート (擬似RT): %s (即時反映)"),
                              clearcoatLabel(s.clearcoatLevel, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 4) {
                const int next =
                    (static_cast<int>(s.trackSurface) + adjustDir + 3) % 3;
                s.trackSurface = static_cast<platform::TrackSurfaceMode>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "伪光追反光路面: %s (实时着色器生效)",
                                   "偽光追反光路面: %s (即時著色器生效)",
                                   "TRACK SURFACE: %s (LIVE)",
                                   "路面質感 (擬似RT): %s (即時反映)"),
                              trackSurfaceLabel(s.trackSurface, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 5) {
                const int next =
                    (static_cast<int>(s.fakeGiLevel) + adjustDir + 3) % 3;
                s.fakeGiLevel = static_cast<platform::FakeGiLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "环境天光补光: %s (实时着色器生效)",
                                   "環境天光補光: %s (即時著色器生效)",
                                   "FAKE SKY GI: %s (LIVE)",
                                   "スカイ補光 (Fake GI): %s (即時反映)"),
                              fakeGiLabel(s.fakeGiLevel, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 6) {
                const int next =
                    (static_cast<int>(s.metalPbrLevel) + adjustDir + 3) % 3;
                s.metalPbrLevel = static_cast<platform::MetalPbrLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "金属材质 PBR (防滚架/护栏): %s (实时生效)",
                                   "金屬材質 PBR (防滾架/護欄): %s (即時生效)",
                                   "METAL PBR (CAGE/FENCE): %s (LIVE)",
                                   "金属 PBR: %s (即時反映)"),
                              metalPbrLabel(s.metalPbrLevel, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 7) {
                const int next =
                    (static_cast<int>(s.ssaoLevel) + adjustDir + 3) % 3;
                s.ssaoLevel = static_cast<platform::SsaoLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "深度接触阴影 SSAO: %s (实时生效)",
                                   "深度接觸陰影 SSAO: %s (即時生效)",
                                   "DEPTH SSAO: %s (LIVE)",
                                   "深度 SSAO: %s (即時反映)"),
                              ssaoLabel(s.ssaoLevel, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 8) {
                const int next =
                    (static_cast<int>(s.ssrMode) + adjustDir + 3) % 3;
                s.ssrMode = static_cast<platform::SsrMode>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "路面屏幕空间反射 SSR: %s (实时生效)",
                                   "路面螢幕空間反射 SSR: %s (即時生效)",
                                   "ROAD SSR: %s (LIVE)",
                                   "路面反射 SSR: %s (即時反映)"),
                              ssrLabel(s.ssrMode, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 9) {
                s.fxaaEnabled = !s.fxaaEnabled;
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "FXAA 3.11 抗锯齿: %s (实时生效)",
                                   "FXAA 3.11 抗鋸齒: %s (即時生效)",
                                   "FXAA 3.11 EDGE AA: %s (LIVE)",
                                   "FXAA 3.11 アンチエイリアス: %s (即時反映)"),
                              s.fxaaEnabled ? onTxt : offTxt);
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 10) {
                const int next =
                    (static_cast<int>(s.casSharpen) + adjustDir + 3) % 3;
                s.casSharpen = static_cast<platform::CasSharpenLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "CAS 锐化: %s (实时生效)",
                                   "CAS 銳化: %s (即時生效)",
                                   "CAS SHARPEN: %s (LIVE)",
                                   "CAS シャープ化: %s (即時反映)"),
                              casLabel(s.casSharpen, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 11) {
                const int next =
                    (static_cast<int>(s.smokeLevel) + adjustDir + 4) % 4;
                s.smokeLevel = static_cast<platform::SmokeLevel>(next);
                updateSwitchPlatformSettings(s, true);
                const bool reloaded =
                    reloadGuestParticlesLive(s.smokeLevel, frame);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              reloaded
                                  ? loc4(lang, "烟雾与粒子特效: %s (实时生效)",
                                         "煙霧與粒子特效: %s (即時生效)",
                                         "SMOKE & PARTICLES: %s (LIVE)",
                                         "煙・パーティクル: %s (即時反映)")
                                  : loc4(lang, "烟雾与粒子特效: %s (已保存)",
                                         "煙霧與粒子特效: %s (已儲存)",
                                         "SMOKE & PARTICLES: %s (SAVED)",
                                         "煙・パーティクル: %s (保存済)"),
                              smokeLabel(s.smokeLevel, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 12) {
                const int next =
                    (static_cast<int>(s.weatherMode) + adjustDir + 7) % 7;
                s.weatherMode = static_cast<platform::WeatherMode>(next);
                updateSwitchPlatformSettings(s, true);
                reloadGuestParticlesLive(s.smokeLevel, frame);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "动态天气与时段: %s (实时生效，雨雷含湿滑物理+音效)",
                                   "動態天氣與時段: %s (即時生效，雨雷含濕滑物理+音效)",
                                   "WEATHER & TOD: %s (LIVE + WET GRIP + SFX)",
                                   "天気・時間帯: %s (即時・音物理対応)"),
                              weatherModeLabel(s.weatherMode, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 13 && (pressed & HidNpadButton_A) != 0) {
                const platform::SmokeLevel prevSmoke = s.smokeLevel;
                platform::applyHandheldSmoothVisualsPreset(s);
                updateSwitchPlatformSettings(s, true);
                if (s.smokeLevel != prevSmoke) {
                    reloadGuestParticlesLive(s.smokeLevel, frame);
                }
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang,
                                   "已套用「掌机高帧流畅预设」(关 SSAO/FXAA/Bloom · 保留电影色与清漆！)",
                                   "已套用「掌機高幀流暢預設」(關 SSAO/FXAA/Bloom · 保留電影色與清漆！)",
                                   "HANDHELD SMOOTH PRESET APPLIED (LIVE!)",
                                   "「携帯モード高FPS」を適用しました (即時反映！)"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 14 && (pressed & HidNpadButton_A) != 0) {
                const platform::SmokeLevel prevSmoke = s.smokeLevel;
                platform::applyNextVisualsPreset(s);
                updateSwitchPlatformSettings(s, true);
                if (s.smokeLevel != prevSmoke) {
                    reloadGuestParticlesLive(s.smokeLevel, frame);
                }
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang,
                                   "已套用「Real Racing Next 写实预设」(全部实时生效！)",
                                   "已套用「Real Racing Next 寫實預設」(全部即時生效！)",
                                   "REAL RACING NEXT REALISM PRESET APPLIED (LIVE!)",
                                   "「Real Racing Next リアル」を適用しました (即時反映！)"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 15 && (pressed & HidNpadButton_A) != 0) {
                platform::applyNextWetShowcasePreset(s);
                s.weatherMode = platform::WeatherMode::Rain;
                updateSwitchPlatformSettings(s, true);
                reloadGuestParticlesLive(s.smokeLevel, frame);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang,
                                   "已套用「雨后真倒影大片预设」(SSR + 镜面赛道 + 降雨！)",
                                   "已套用「雨後真倒影大片預設」(SSR + 鏡面賽道 + 降雨！)",
                                   "WET SSR SHOWCASE + RAIN APPLIED (LIVE!)",
                                   "「ウェット鏡面 SSR + 雨」を適用しました！"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.nextRow == 16 && (pressed & HidNpadButton_A) != 0) {
                const platform::SmokeLevel prevSmoke = s.smokeLevel;
                platform::applyStockVisualsPreset(s);
                s.weatherMode = platform::WeatherMode::Auto;
                updateSwitchPlatformSettings(s, true);
                if (s.smokeLevel != prevSmoke) {
                    reloadGuestParticlesLive(s.smokeLevel, frame);
                }
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang,
                                   "已恢复原版纯净画质 (可随时切回 Next 对比)",
                                   "已恢復原版純淨畫質 (可隨時切回 Next 對比)",
                                   "RESTORED PURE STOCK VISUALS (LIVE A/B)",
                                   "オリジナル標準画質に戻しました (即時 A/B 比較可)"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            }
        }
        if ((pressed & HidNpadButton_B) != 0) {
            g_ui.open = false;
            g_ui.dirty = true;
            appendGuestBootLine(kMoneyLogPath, "money-overlay-close", frame, 0,
                                "source=B tab=next");
        }
        return true;
    }

    // -----------------------------------------------------------------------
    // TAB 1 INPUT: SWITCH SYSTEM & GRAPHICS
    // -----------------------------------------------------------------------
    if (g_ui.activeTab == 1) {
        if (stepV) {
            g_ui.switchRow =
                (g_ui.switchRow + dirV + kSwitchRowCount) % kSwitchRowCount;
            g_ui.resetSaveArmed = false;
            g_ui.statusMsg[0] = '\0';
            g_ui.dirty = true;
        }
        if (g_ui.switchRow == 9) {
            platform::SwitchSettings s = switchPlatformSettings();
            if ((pressed & HidNpadButton_A) != 0) {
                char editBuf[64]{};
                std::snprintf(editBuf, sizeof(editBuf), "%s", s.playerName);
                if (promptSwitchTextInput(
                        loc4(lang, "车手昵称", "車手暱稱", "Driver Profile Name", "ドライバー名"),
                        loc4(lang, "留空点确定可恢复默认 Guest", "留空點確定可恢復預設 Guest",
                             "Blank + OK restores Guest default", "空欄で決定すると Guest に戻ります"),
                        editBuf, sizeof(editBuf), 32)) {
                    std::snprintf(s.playerName, sizeof(s.playerName), "%s",
                                  editBuf);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                        s.playerName[0] != '\0'
                            ? loc4(lang, "昵称已保存 (重新进入个人资料生效)",
                                   "暱稱已儲存 (重新進入個人資料生效)",
                                   "NAME SAVED (RE-ENTER PROFILE)",
                                   "名前を保存しました (プロフィール再表示で反映)")
                            : loc4(lang, "已恢复默认车手昵称 (Guest)",
                                   "已恢復預設車手暱稱 (Guest)",
                                   "NAME RESET TO DEFAULT (GUEST)",
                                   "初期名 (Guest) に戻しました"));
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                    char diag[128];
                    std::snprintf(diag, sizeof(diag), "len=%u source=swkbd",
                                  static_cast<unsigned>(
                                      std::strlen(s.playerName)));
                    appendGuestBootLine(kMoneyLogPath, "player-name-updated",
                                        frame, 1, diag);
                }
            } else if ((pressed & HidNpadButton_X) != 0 &&
                       s.playerName[0] != '\0') {
                s.playerName[0] = '\0';
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang, "已恢复默认车手昵称 (Guest)",
                                   "已恢復預設車手暱稱 (Guest)",
                                   "NAME RESET TO DEFAULT (GUEST)",
                                   "初期名 (Guest) に戻しました"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
                appendGuestBootLine(kMoneyLogPath, "player-name-updated", frame,
                                    0, "len=0 source=clear");
            }
        }
        const int adjustDir =
            stepH ? dirH : (((pressed & HidNpadButton_A) != 0) ? 1 : 0);
        if (adjustDir != 0) {
            platform::SwitchSettings s = switchPlatformSettings();
            if (g_ui.switchRow == 0) {
                const platform::OverlayLanguage nextLang =
                    platform::stepOverlayLanguage(currentOverlayLang(s),
                                                  adjustDir);
                platform::setOverlayLanguage(s, nextLang);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(
                    g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                    loc4(nextLang,
                         "菜单语言已切换为：简体中文 (重启游戏同步原版界面)",
                         "選單語言已切換為：繁體中文 (重啟遊戲同步原版介面)",
                         "LANGUAGE: ENGLISH (RESTART TO SYNC GAME UI)",
                         "日本語に切り替えました (再起動でゲーム本編も同期)"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 1) {
                const int next =
                    (static_cast<int>(s.rumbleLevel) + adjustDir + 4) % 4;
                s.rumbleLevel = static_cast<platform::RumbleLevel>(next);
                updateSwitchPlatformSettings(s, true);
                if (s.rumbleLevel != platform::RumbleLevel::Off) {
                    triggerSwitchRumblePulse(
                        pad, platform::rumbleLevelScale(s.rumbleLevel) * 0.7f,
                        8u);
                }
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "HD 震动: %s (已保存)",
                                   "HD 震動: %s (已儲存)",
                                   "HD RUMBLE: %s (SAVED)",
                                   "HD振動: %s (保存済)"),
                              rumbleLabel(s.rumbleLevel, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 2) {
                s.gyroEnabled = !s.gyroEnabled;
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "体感转向: %s (已保存)",
                                   "體感轉向: %s (已儲存)",
                                   "GYRO STEERING: %s (SAVED)",
                                   "ジャイロ操作: %s (保存済)"),
                              s.gyroEnabled ? onTxt : offTxt);
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 3) {
                s.gyroSensitivityPct = platform::clampInt(
                    s.gyroSensitivityPct + adjustDir * 10, 40, 200);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "体感灵敏度: %d%% (已保存)",
                                   "體感靈敏度: %d%% (已儲存)",
                                   "GYRO SENSITIVITY: %d%% (SAVED)",
                                   "ジャイロ感度: %d%% (保存済)"),
                              s.gyroSensitivityPct);
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 4) {
                s.gyroInvert = !s.gyroInvert;
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "体感反转: %s (已保存)",
                                   "體感反轉: %s (已儲存)",
                                   "GYRO INVERT: %s (SAVED)",
                                   "ジャイロ反転: %s (保存済)"),
                              s.gyroInvert
                                  ? loc4(lang, "反转", "反轉", "ON", "反転")
                                  : loc4(lang, "正常", "正常", "OFF", "標準"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 5) {
                const int next =
                    (static_cast<int>(s.resolutionMode) + adjustDir + 3) % 3;
                s.resolutionMode = static_cast<platform::ResolutionMode>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "分辨率模式: %s (重启生效)",
                                   "解析度模式: %s (重啟生效)",
                                   "RES: %s (NEXT LAUNCH)",
                                   "解像度: %s (再起動で適用)"),
                              resModeLabel(s.resolutionMode, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 6) {
                const int next =
                    (static_cast<int>(s.graphicsPreset) + adjustDir + 4) % 4;
                s.graphicsPreset = static_cast<platform::GraphicsPreset>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "画质预设: %s (重启生效)",
                                   "畫質預設: %s (重啟生效)",
                                   "GFX: %s (NEXT LAUNCH)",
                                   "画質プリセット: %s (再起動で適用)"),
                              graphicsLabel(s.graphicsPreset, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 7) {
                const int next =
                    (static_cast<int>(s.casSharpen) + adjustDir + 3) % 3;
                s.casSharpen = static_cast<platform::CasSharpenLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              loc4(lang, "CAS 锐化: %s (实时生效)",
                                   "CAS 銳化: %s (即時生效)",
                                   "CAS SHARPEN: %s (LIVE)",
                                   "CAS シャープ化: %s (即時反映)"),
                              casLabel(s.casSharpen, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 8) {
                const int next =
                    (static_cast<int>(s.smokeLevel) + adjustDir + 4) % 4;
                s.smokeLevel = static_cast<platform::SmokeLevel>(next);
                updateSwitchPlatformSettings(s, true);
                const bool reloaded =
                    reloadGuestParticlesLive(s.smokeLevel, frame);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              reloaded
                                  ? loc4(lang, "烟雾与粒子特效: %s (实时生效)",
                                         "煙霧與粒子特效: %s (即時生效)",
                                         "SMOKE & PARTICLES: %s (LIVE)",
                                         "煙・パーティクル: %s (即時反映)")
                                  : loc4(lang, "烟雾与粒子特效: %s (已保存)",
                                         "煙霧與粒子特效: %s (已儲存)",
                                         "SMOKE & PARTICLES: %s (SAVED)",
                                         "煙・パーティクル: %s (保存済)"),
                              smokeLabel(s.smokeLevel, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 10) {
                s.videoCaptureEnabled = !s.videoCaptureEnabled;
                updateSwitchPlatformSettings(s, true);
                const SwitchRecordingStatus recSt = getSwitchRecordingStatus();
                if (s.videoCaptureEnabled) {
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                        recSt.nativeInitialized
                            ? loc4(lang, "原生 30 秒相册录屏已开启 (长按截图键)",
                                   "原生 30 秒相簿錄影已開啟 (長按截圖鍵)",
                                   "30s ALBUM CAPTURE ON (HOLD CAPTURE)",
                                   "30秒アルバム録画オン (撮影ボタン長押し)")
                            : loc4(lang, "已开启录屏配置 (仅实机安装版 NSP 生效)",
                                   "已開啟錄影設定 (僅實機安裝版 NSP 生效)",
                                   "CAPTURE SAVED ON (REAL SWITCH NSP ONLY)",
                                   "録画設定オン (実機 NSP のみ有効)"));
                } else {
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                                  loc4(lang, "原生 30 秒相册录屏已关闭 (已保存)",
                                       "原生 30 秒相簿錄影已關閉 (已儲存)",
                                       "30s ALBUM CAPTURE OFF (SAVED)",
                                       "30秒アルバム録画オフ (保存済)"));
                }
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 11) {
                if ((pressed & HidNpadButton_A) != 0) {
                    char msg[160]{};
                    const SwitchRecordingStatus recSt =
                        getSwitchRecordingStatus();
                    if (recSt.sdActive) {
                        const bool ok =
                            stopCustomSdRecording(msg, sizeof(msg), lang);
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      "%s", msg);
                        g_ui.statusIsError = !ok;
                        if (ok) {
                            std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg),
                                          "%s", msg);
                            g_ui.toastFramesRemaining = 210;
                        }
                    } else {
                        const bool ok = startCustomSdRecording(
                            s.recordDurationSec, msg, sizeof(msg), lang);
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      "%s", msg);
                        g_ui.statusIsError = !ok;
                        if (ok) {
                            s.videoCaptureEnabled = true;
                            updateSwitchPlatformSettings(s, true);
                            g_ui.open = false;
                            std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg),
                                          "%s", msg);
                            g_ui.toastFramesRemaining = 180;
                        }
                    }
                    g_ui.dirty = true;
                } else if (stepH) {
                    s.recordDurationSec = recorder::stepRecordDurationSec(
                        s.recordDurationSec, dirH);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg),
                        loc4(lang, "SD 卡录屏时长: %s (按 A 开始，保存至 recordings/)",
                             "SD 卡錄影時長: %s (按 A 開始，儲存至 recordings/)",
                             "SD REC DURATION: %s (PRESS A TO START)",
                             "SD 録画時間: %s (A で開始・recordings/ 保存)"),
                        recorder::recordDurationLabel(s.recordDurationSec, lang));
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                }
            } else if (g_ui.switchRow == 12 &&
                       (pressed & HidNpadButton_A) != 0) {
                const float scale =
                    s.rumbleLevel == platform::RumbleLevel::Off
                        ? 0.65f
                        : platform::rumbleLevelScale(s.rumbleLevel);
                triggerSwitchRumblePulse(pad, scale, 18u);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang, "已发送 HD 震动测试脉冲！",
                                   "已發送 HD 震動測試脈衝！",
                                   "HD RUMBLE TEST PULSE SENT!",
                                   "HD振動テストパルスを送信しました！"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 13 &&
                       (pressed & HidNpadButton_A) != 0) {
                const bool dismissed =
                    dismissGuestTutorialSpotlight("manual-overlay");
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              dismissed
                                  ? loc4(lang, "已解除教程遮罩！", "已解除教學遮罩！",
                                         "TUTORIAL OVERLAY DISMISSED!",
                                         "チュートリアル遮蔽を解除しました！")
                                  : loc4(lang, "当前没有卡住的教程遮罩", "目前沒有卡住的教學遮罩",
                                         "NO STUCK TUTORIAL OVERLAY ACTIVE",
                                         "停止中のチュートリアルはありません"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
                if (dismissed) {
                    g_ui.open = false;
                    g_ui.toastFramesRemaining = 120;
                    std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg), "%s",
                                  loc4(lang, "教程红手遮罩已解除", "教學紅手遮罩已解除",
                                       "TUTORIAL OVERLAY DISMISSED",
                                       "チュートリアル遮蔽を解除しました"));
                }
            } else if (g_ui.switchRow == 14 &&
                       (pressed & HidNpadButton_A) != 0) {
                if (!g_ui.resetSaveArmed) {
                    g_ui.resetSaveArmed = true;
                    if (s.rumbleLevel != platform::RumbleLevel::Off) {
                        triggerSwitchRumblePulse(pad, 0.45f, 8u);
                    }
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                        loc4(lang, "再按一次 A 确认重置新手档 (旧档会先自动备份)",
                             "再按一次 A 確認重設新手檔 (舊檔會先自動備份)",
                             "PRESS A AGAIN TO RESET (BACKUP + EXIT)",
                             "もう一度 A で初期化実行 (自動バックアップ後終了)"));
                    g_ui.statusIsError = true;
                    g_ui.dirty = true;
                } else {
                    const SaveResetReport rep = resetGuestSaveData();
                    g_ui.resetSaveArmed = false;
                    g_ui.resetExitCountdown = 75;
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg),
                        loc4(lang, "新手存档已重置 (%u 文件已备份) - 即将退出",
                             "新手存檔已重設 (%u 檔案已備份) - 即將離開",
                             "SAVE RESET (%u DEL, BACKUP OK) - EXITING",
                             "セーブ初期化完了 (%u 件退避) - 終了します"),
                        rep.removedFiles);
                    g_ui.statusIsError = !rep.ok;
                    g_ui.dirty = true;
                    char diag[128];
                    std::snprintf(diag, sizeof(diag),
                                  "removed=%u backed_up=%u",
                                  rep.removedFiles, rep.backedUpFiles);
                    appendGuestBootLine(kMoneyLogPath, "save-reset-overlay",
                                        frame, rep.ok ? 1 : 0, diag);
                    flushGuestBootLog(kMoneyLogPath);
                }
            }
        }
        if ((pressed & HidNpadButton_B) != 0) {
            g_ui.open = false;
            g_ui.resetSaveArmed = false;
            g_ui.dirty = true;
            appendGuestBootLine(kMoneyLogPath, "money-overlay-close", frame, 0,
                                "source=B tab=switch");
        }
        return true;
    }

    // -----------------------------------------------------------------------
    // TAB 2 INPUT: CHASE CAM, DRIFT PHYSICS, CONTROLS, MANUAL SHIFT & KEYMAP
    // -----------------------------------------------------------------------
    if (g_ui.activeTab == 2) {
        if (stepV) {
            g_ui.controlsRow =
                (g_ui.controlsRow + dirV + kControlsRowCount) %
                kControlsRowCount;
            if (g_ui.controlsRow < g_ui.controlsScroll) {
                g_ui.controlsScroll = g_ui.controlsRow;
            } else if (g_ui.controlsRow >= g_ui.controlsScroll + kControlsVisibleRows) {
                g_ui.controlsScroll = g_ui.controlsRow - kControlsVisibleRows + 1;
            }
            g_ui.controlsScroll = platform::clampInt(
                g_ui.controlsScroll, 0, kControlsRowCount - kControlsVisibleRows);
            g_ui.statusMsg[0] = '\0';
            g_ui.dirty = true;
        }
        platform::SwitchSettings s = switchPlatformSettings();
        if ((pressed & HidNpadButton_Y) != 0 && g_ui.controlsRow <= 10) {
            platform::resetAllCamTuning(s);
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          loc4(lang, "已重置车尾 NFS19 与驾驶舱镜头参数为默认值",
                               "已重置車尾 NFS19 與駕駛艙鏡頭參數為預設值",
                               "ALL CHASE & COCKPIT CAMERA TUNING RESET TO DEFAULTS",
                               "後方 NFS19 ＆ コックピットカメラ設定を初期化しました"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
            return true;
        }
        if (g_ui.controlsRow >= kControlsKeyRowFirst &&
            g_ui.controlsRow <= kControlsKeyRowLast) {
            if ((pressed & HidNpadButton_A) != 0) {
                g_ui.capturingKeyRow = g_ui.controlsRow;
                g_ui.captureWaitRelease = true;
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang, "请按下任意实体按键进行绑定 (按 - 取消)...",
                                   "請按下任意實體按鍵進行綁定 (按 - 取消)...",
                                   "PRESS ANY PHYSICAL BUTTON (- TO CANCEL)...",
                                   "割り当てるボタンを押してください (- で取消)..."));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
                return true;
            }
            if (stepH) {
                platform::SwitchBindButton& field =
                    keyFieldForRow(s, g_ui.controlsRow);
                const int cnt = static_cast<int>(platform::SwitchBindButton::Count);
                const int next = (static_cast<int>(field) + dirH + cnt) % cnt;
                field = static_cast<platform::SwitchBindButton>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(
                    g_ui.statusMsg, sizeof(g_ui.statusMsg),
                    loc4(lang, "按键已改为 [ %s ] (已保存)",
                         "按鍵已改為 [ %s ] (已儲存)",
                         "KEY SET TO [ %s ] (SAVED)",
                         "キーを [ %s ] に変更しました (保存済)"),
                    platform::switchBindButtonDisplayName(field, lang));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            }
        } else if (g_ui.controlsRow == kControlsPresetRow) {
            if ((pressed & HidNpadButton_A) != 0) {
                platform::resetDefaultKeyMap(s);
                s.joyconWheelMode = false;
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang, "已恢复默认手柄按键 (ZR油门/ZL刹车/R升挡/L降挡)",
                                   "已恢復預設手把按鍵 (ZR油門/ZL煞車/R升檔/L降檔)",
                                   "DEFAULT KEYS RESTORED (ZR/ZL/R/L)",
                                   "標準キー設定に戻しました (ZR/ZL/R/L)"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if ((pressed & HidNpadButton_X) != 0) {
                platform::applyJoyConWheelPreset(s);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                              loc4(lang, "已套用官方方向盘预设 (横握陀螺仪 + SR油门/SL刹车)",
                                   "已套用官方方向盤預設 (橫握陀螺儀 + SR油門/SL煞車)",
                                   "JOY-CON WHEEL PRESET APPLIED (GYRO + SR/SL)",
                                   "Joy-Con ハンドル設定を適用しました (ジャイロ + SR/SL)"));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            }
        } else {
            const int adjustDir =
                stepH ? dirH : (((pressed & HidNpadButton_A) != 0) ? 1 : 0);
            if (adjustDir != 0) {
                if (g_ui.controlsRow == 0) {
                    const int next = (static_cast<int>(s.chaseCamStyle) + adjustDir + 3) % 3;
                    s.chaseCamStyle = static_cast<platform::ChaseCamStyle>(next);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "车尾动态视角: %s (实时生效，仅作用于车尾视角)",
                                       "車尾動態視角: %s (即時生效，僅作用於車尾視角)",
                                       "CHASE CAM: %s (LIVE ON REAR CHASE VIEW)",
                                       "後方カメラ: %s (即時反映・後方視点のみ)"),
                                  chaseCamLabel(s.chaseCamStyle, lang));
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow >= 1 && g_ui.controlsRow <= 5) {
                    if (s.chaseCamStyle == platform::ChaseCamStyle::Stock) {
                        s.chaseCamStyle = platform::ChaseCamStyle::Nfs19Dynamic;
                    }
                    if (g_ui.controlsRow == 1) {
                        s.nfsCamDistPct = platform::clampInt(s.nfsCamDistPct + adjustDir * 5, 65, 140);
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      loc4(lang, "NFS19 镜头距离: %d%% (实时生效)",
                                           "NFS19 鏡頭距離: %d%% (即時生效)",
                                           "NFS19 CAM DISTANCE: %d%% (LIVE)",
                                           "NFS19 カメラ距離: %d%% (即時反映)"),
                                      s.nfsCamDistPct);
                    } else if (g_ui.controlsRow == 2) {
                        s.nfsCamHeightPct = platform::clampInt(s.nfsCamHeightPct + adjustDir * 5, 65, 140);
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      loc4(lang, "NFS19 镜头高度: %d%% (实时生效)",
                                           "NFS19 鏡頭高度: %d%% (即時生效)",
                                           "NFS19 CAM HEIGHT: %d%% (LIVE)",
                                           "NFS19 カメラ高さ: %d%% (即時反映)"),
                                      s.nfsCamHeightPct);
                    } else if (g_ui.controlsRow == 3) {
                        s.nfsCamFovOffset = platform::clampInt(s.nfsCamFovOffset + adjustDir * 2, -12, 18);
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      loc4(lang, "NFS19 广角 FOV 偏移: %+d\xC2\xB0 (实时生效)",
                                           "NFS19 廣角 FOV 偏移: %+d\xC2\xB0 (即時生效)",
                                           "NFS19 WIDE FOV OFFSET: %+d deg (LIVE)",
                                           "NFS19 広角 FOV 補正: %+d\xC2\xB0 (即時反映)"),
                                      s.nfsCamFovOffset);
                    } else if (g_ui.controlsRow == 4) {
                        s.nfsCamDriftSwingPct = platform::clampInt(s.nfsCamDriftSwingPct + adjustDir * 10, 0, 150);
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      loc4(lang, "NFS19 甩尾锁定/摆幅: %d%% (实时生效)",
                                           "NFS19 甩尾鎖定/擺幅: %d%% (即時生效)",
                                           "NFS19 DRIFT SWING: %d%% (LIVE)",
                                           "NFS19 ドリフト振れ: %d%% (即時反映)"),
                                      s.nfsCamDriftSwingPct);
                    } else {
                        s.nfsCamRollPct = platform::clampInt(s.nfsCamRollPct + adjustDir * 10, 0, 150);
                        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                      loc4(lang, "NFS19 侧倾与拉近强度: %d%% (实时生效)",
                                           "NFS19 側傾與拉近強度: %d%% (即時生效)",
                                           "NFS19 ROLL & PULL-IN: %d%% (LIVE)",
                                           "NFS19 ロール・接近: %d%% (即時反映)"),
                                      s.nfsCamRollPct);
                    }
                    updateSwitchPlatformSettings(s, true);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 6) {
                    s.cockpitSeatForeCm = platform::clampInt(s.cockpitSeatForeCm + adjustDir * 2, -8, 14);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "驾驶舱座椅前后: %+d cm (实时生效)",
                                       "駕駛艙座椅前後: %+d cm (即時生效)",
                                       "COCKPIT SEAT FORE/AFT: %+d cm (LIVE)",
                                       "座席前後位置: %+d cm (即時反映)"),
                                  s.cockpitSeatForeCm);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 7) {
                    s.cockpitSeatHeightCm = platform::clampInt(s.cockpitSeatHeightCm + adjustDir, -10, 4);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "驾驶舱座椅高度: %+d cm (实时生效)",
                                       "駕駛艙座椅高度: %+d cm (即時生效)",
                                       "COCKPIT SEAT HEIGHT: %+d cm (LIVE)",
                                       "座席高さ位置: %+d cm (即時反映)"),
                                  s.cockpitSeatHeightCm);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 8) {
                    s.cockpitFovOffset = platform::clampInt(s.cockpitFovOffset + adjustDir * 2, -15, 20);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "第一人称/驾驶舱 FOV 偏移: %+d\xC2\xB0 (实时生效)",
                                       "第一人稱/駕駛艙 FOV 偏移: %+d\xC2\xB0 (即時生效)",
                                       "COCKPIT / 1P FOV OFFSET: %+d deg (LIVE)",
                                       "コックピット FOV 補正: %+d\xC2\xB0 (即時反映)"),
                                  s.cockpitFovOffset);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 9) {
                    s.cockpitLookApexPct = platform::clampInt(s.cockpitLookApexPct + adjustDir * 15, 0, 150);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "驾驶舱动态看弯/头部晃动: %d%% (实时生效)",
                                       "駕駛艙動態看彎/頭部晃動: %d%% (即時生效)",
                                       "COCKPIT LOOK-TO-APEX: %d%% (LIVE)",
                                       "コックピット視線追従: %d%% (即時反映)"),
                                  s.cockpitLookApexPct);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 10) {
                    const int next = (static_cast<int>(s.wiperMode) + adjustDir + 3) % 3;
                    s.wiperMode = static_cast<platform::WiperMode>(next);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "挡风玻璃双雨刷: %s (驾驶舱雨天实时生效)",
                                       "擋風玻璃雙雨刷: %s (駕駛艙雨天即時生效)",
                                       "WINDSHIELD WIPERS: %s (LIVE IN RAIN)",
                                       "フロントワイパー: %s (雨天即時反映)"),
                                  wiperModeLabel(s.wiperMode, lang));
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 11) {
                    const int next = (static_cast<int>(s.driftPhysicsMode) + adjustDir + 4) % 4;
                    s.driftPhysicsMode = static_cast<platform::DriftPhysicsMode>(next);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "漂移与拉力物理: %s (实时生效，全车通用)",
                                       "甩尾與拉力物理: %s (即時生效，全車通用)",
                                       "DRIFT & RALLY PHYSICS: %s (LIVE ALL CARS)",
                                       "ドリフト＆ラリー物理: %s (即時反映・全車対応)"),
                                  driftPhysicsLabel(s.driftPhysicsMode, lang));
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 12) {
                    s.manualTransmission = !s.manualTransmission;
                    updateSwitchPlatformSettings(s, true);
                    syncGuestManualTransmission(s.manualTransmission, frame);
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg),
                        s.manualTransmission
                            ? loc4(lang, "换挡模式: 手动拨片 (实时生效 · 升挡:%s / 降挡:%s)",
                                   "換檔模式: 手動撥片 (即時生效 · 升檔:%s / 降檔:%s)",
                                   "TRANSMISSION: MANUAL (LIVE · UP:%s / DN:%s)",
                                   "シフト: マニュアル (即時反映 · UP:%s / DN:%s)")
                            : loc4(lang, "换挡模式: 自动挡 (实时生效)",
                                   "換檔模式: 自動檔 (即時生效)",
                                   "TRANSMISSION: AUTOMATIC (LIVE)",
                                   "シフト: オートマ (即時反映)"),
                        platform::switchBindButtonDisplayName(s.keyUpshift, lang),
                        platform::switchBindButtonDisplayName(s.keyDownshift, lang));
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 13) {
                    s.rightStickPedal = !s.rightStickPedal;
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg),
                        loc4(lang, "右摇杆线性油门/刹车: %s (实时生效)",
                             "右搖桿線性油門/煞車: %s (即時生效)",
                             "R-STICK LINEAR PEDAL: %s (LIVE)",
                             "Rスティック線形ペダル: %s (即時反映)"),
                        s.rightStickPedal ? onTxt : offTxt);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 14) {
                    s.joyconWheelMode = !s.joyconWheelMode;
                    if (s.joyconWheelMode) {
                        s.gyroEnabled = true;
                    }
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg),
                        loc4(lang, "官方方向盘模式: %s (已切换横握陀螺仪)",
                             "官方方向盤模式: %s (已切換橫握陀螺儀)",
                             "JOY-CON WHEEL MODE: %s (SAVED)",
                             "Joy-Con ハンドルモード: %s (保存済)"),
                        s.joyconWheelMode ? onTxt : offTxt);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 15) {
                    s.steerDeadzonePct = platform::clampInt(
                        s.steerDeadzonePct + adjustDir, 0, 25);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "转向死区: %d%% (实时生效)",
                                       "轉向死區: %d%% (即時生效)",
                                       "STEER DEADZONE: %d%% (LIVE)",
                                       "ステア不感帯: %d%% (即時反映)"),
                                  s.steerDeadzonePct);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                } else if (g_ui.controlsRow == 16) {
                    s.steerCurvePct = platform::clampInt(
                        s.steerCurvePct + adjustDir * 10, 100, 200);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  loc4(lang, "转向曲线指数: %.2f (实时生效)",
                                       "轉向曲線指數: %.2f (即時生效)",
                                       "STEER CURVE: %.2f (LIVE)",
                                       "ステア感度カーブ: %.2f (即時反映)"),
                                  static_cast<double>(s.steerCurvePct) / 100.0);
                    g_ui.statusIsError = false;
                    g_ui.dirty = true;
                }
            }
        }
        if ((pressed & HidNpadButton_X) != 0 && g_ui.controlsRow != kControlsPresetRow) {
            platform::applyJoyConWheelPreset(s);
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          loc4(lang, "已套用官方方向盘预设 (横握陀螺仪 + SR油门/SL刹车)",
                               "已套用官方方向盤預設 (橫握陀螺儀 + SR油門/SL煞車)",
                               "JOY-CON WHEEL PRESET APPLIED (GYRO + SR/SL)",
                               "Joy-Con ハンドル設定を適用しました (ジャイロ + SR/SL)"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        }
        if ((pressed & HidNpadButton_B) != 0) {
            g_ui.open = false;
            g_ui.capturingKeyRow = -1;
            g_ui.dirty = true;
            appendGuestBootLine(kMoneyLogPath, "money-overlay-close", frame, 0,
                                "source=B tab=controls");
        }
        return true;
    }

    // -----------------------------------------------------------------------
    // TAB 0 INPUT: SAVE SLOTS, CURRENCY EDITOR & REWARD MULTIPLIER
    // -----------------------------------------------------------------------
    if (stepV) {
        g_ui.selectedRow =
            (g_ui.selectedRow + dirV + kCurrencyRowCount) % kCurrencyRowCount;
        g_ui.slotSwitchArmed = false;
        g_ui.slotResetArmed = false;
        g_ui.statusMsg[0] = '\0';
        g_ui.dirty = true;
    }

    if (stepH) {
        g_ui.statusMsg[0] = '\0';
        g_ui.slotSwitchArmed = false;
        g_ui.slotResetArmed = false;
        if (g_ui.selectedRow == 0) {
            g_ui.editRs = currency::computeTargetBalance(
                g_ui.editRs, dirH * kRsSteps[g_ui.stepIndex], true,
                currency::kMaxRs);
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 1) {
            g_ui.editGold = currency::computeTargetBalance(
                g_ui.editGold, dirH * kGoldSteps[g_ui.stepIndex], true,
                currency::kMaxGold);
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 2) {
            g_ui.editMs = currency::computeTargetBalance(
                g_ui.editMs, dirH * kMsSteps[g_ui.stepIndex], true,
                currency::kMaxMs);
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 3) {
            g_ui.resetMsDaily = !g_ui.resetMsDaily;
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 4) {
            platform::SwitchSettings s = switchPlatformSettings();
            s.rewardMultiplier =
                platform::stepRewardMultiplier(s.rewardMultiplier, dirH);
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          loc4(lang, "赛事奖励倍率已设为 %dx (R$/金币/M$/声望实时生效)",
                               "賽事獎勵倍率已設為 %dx (R$/金幣/M$/聲望即時生效)",
                               "REWARD MULTIPLIER: %dx (LIVE & SAVED)",
                               "レース報酬倍率: %dx (即時反映・保存済)"),
                          s.rewardMultiplier);
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 5) {
            platform::SwitchSettings s = switchPlatformSettings();
            s.unlockAllContent = !s.unlockAllContent;
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          s.unlockAllContent
                              ? loc4(lang, "全解锁模式已开启 (已保存 · 重启游戏生效)",
                                     "全解鎖模式已開啟 (已儲存 · 重啟遊戲生效)",
                                     "FULL UNLOCK ON (SAVED - REBOOT TO APPLY)",
                                     "全アンロック: オン (保存済・再起動で適用)")
                              : loc4(lang, "全解锁模式已关闭 (重启恢复线性解锁流程)",
                                     "全解鎖模式已關閉 (重啟恢復線性解鎖流程)",
                                     "FULL UNLOCK OFF (REBOOT FOR LINEAR PROGRESSION)",
                                     "全アンロック: オフ (再起動で通常進行へ復帰)"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        }
    }

    if ((pressed & HidNpadButton_ZL) != 0) {
        if (g_ui.stepIndex > 0) --g_ui.stepIndex;
        g_ui.dirty = true;
    }
    if ((pressed & HidNpadButton_ZR) != 0) {
        if (g_ui.stepIndex < 4) ++g_ui.stepIndex;
        g_ui.dirty = true;
    }
    if ((pressed & HidNpadButton_X) != 0) {
        g_ui.editRs = currency::kPresetRs;
        g_ui.editGold = currency::kPresetGold;
        g_ui.editMs = currency::kPresetMs;
        g_ui.resetMsDaily = true;
        g_ui.statusIsError = false;
        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                      loc4(lang, "已载入满额预设 - 按 A 保存到存档",
                           "已載入滿額預設 - 按 A 儲存至存檔",
                           "PRESET LOADED - PRESS A TO SAVE",
                           "最大プリセット読込済 - A でセーブに保存"));
        g_ui.dirty = true;
    }
    if ((pressed & HidNpadButton_Y) != 0) {
        syncLiveBalancesIntoEditor();
    }
    if ((pressed & HidNpadButton_A) != 0) {
        if (g_ui.selectedRow == 3) {
            g_ui.resetMsDaily = !g_ui.resetMsDaily;
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 4) {
            platform::SwitchSettings s = switchPlatformSettings();
            s.rewardMultiplier =
                platform::stepRewardMultiplier(s.rewardMultiplier, 1);
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          loc4(lang, "赛事奖励倍率已设为 %dx (实时生效)",
                               "賽事獎勵倍率已設為 %dx (即時生效)",
                               "REWARD MULTIPLIER: %dx (LIVE & SAVED)",
                               "レース報酬倍率: %dx (即時反映・保存済)"),
                          s.rewardMultiplier);
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 5) {
            platform::SwitchSettings s = switchPlatformSettings();
            s.unlockAllContent = !s.unlockAllContent;
            updateSwitchPlatformSettings(s, true);
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          s.unlockAllContent
                              ? loc4(lang, "全解锁模式已开启 (已保存 · 重启游戏生效)",
                                     "全解鎖模式已開啟 (已儲存 · 重啟遊戲生效)",
                                     "FULL UNLOCK ON (SAVED - REBOOT TO APPLY)",
                                     "全アンロック: オン (保存済・再起動で適用)")
                              : loc4(lang, "全解锁模式已关闭 (重启恢复线性解锁流程)",
                                     "全解鎖模式已關閉 (重啟恢復線性解鎖流程)",
                                     "FULL UNLOCK OFF (REBOOT FOR LINEAR PROGRESSION)",
                                     "全アンロック: オフ (再起動で通常進行へ復帰)"));
            g_ui.statusIsError = false;
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 6) {
            g_ui.editRs = currency::kPresetRs;
            g_ui.editGold = currency::kPresetGold;
            g_ui.editMs = currency::kPresetMs;
            g_ui.resetMsDaily = true;
            g_ui.statusIsError = false;
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                          loc4(lang, "已载入满额预设 - 按 A 保存到存档",
                               "已載入滿額預設 - 按 A 儲存至存檔",
                               "PRESET LOADED - PRESS A TO SAVE",
                               "最大プリセット読込済 - A でセーブに保存"));
            g_ui.selectedRow = 7;
            g_ui.dirty = true;
        } else if (g_ui.selectedRow == 8) {
            // Jump directly into GBA 7-Slot Save Manager (Tab 5)!
            switchPlatformFlushDeferredSave();
            invalidateSaveSlotCache();
            g_ui.activeTab = 5;
            g_ui.saveSlotRow = gbaSlotRowForId(guestActiveSaveSlot());
            g_ui.slotSwitchArmed = false;
            g_ui.slotSaveArmed = false;
            g_ui.slotResetArmed = false;
            g_ui.statusMsg[0] = '\0';
            syncLiveBalancesIntoEditor();
            g_ui.dirty = true;
        } else {
            applyEditorChanges(frame);
        }
    }
    if ((pressed & HidNpadButton_B) != 0) {
        g_ui.open = false;
        g_ui.slotSwitchArmed = false;
        g_ui.slotResetArmed = false;
        g_ui.dirty = true;
        appendGuestBootLine(kMoneyLogPath, "money-overlay-close", frame, 0,
                            "source=B");
    }
    return true;
}

void renderGuestMoneyOverlay(int screenWidth, int screenHeight) {
    const bool showPanel = g_ui.open;
    const bool showToast = !showPanel && g_ui.toastMsg[0] != '\0' &&
                           g_ui.toastFramesRemaining > 0;
    if (!showPanel && !showToast) {
        return;
    }
    if (showToast) {
        --g_ui.toastFramesRemaining;
        if (g_ui.toastFramesRemaining <= 0) {
            g_ui.toastMsg[0] = '\0';
        }
    }
    if (!ensureOverlayGl()) {
        return;
    }

    const bool showPicker = showPanel && (g_ui.pickerMode != PickerMode::None);
    const int sw = screenWidth > 0 ? screenWidth : 1280;
    const int sh = screenHeight > 0 ? screenHeight : 720;
    const int cw = showPicker ? kPickerW : (showPanel ? kPanelW : kToastW);
    const int ch = showPicker ? kPickerH : (showPanel ? kPanelH : kToastH);

    // Save ALL GL state we touch (including vertex attribute arrays 0 and 1).
    GLint prevProg = 0, prevFbo = 0, prevActiveTex = 0, prevTex = 0;
    GLint prevArrayBuf = 0, prevElemBuf = 0, prevUnpack = 4;
    GLint prevVp[4] = {0, 0, 0, 0};
    GLint prevBlendSrcRgb = GL_ONE, prevBlendDstRgb = GL_ZERO;
    GLint prevBlendSrcA = GL_ONE, prevBlendDstA = GL_ZERO;
    GLboolean prevColorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    const GLboolean hadScissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean hadDepth = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean hadCull = glIsEnabled(GL_CULL_FACE);
    const GLboolean hadBlend = glIsEnabled(GL_BLEND);

    struct SavedAttrib {
        GLint enabled;
        GLint size;
        GLint type;
        GLint normalized;
        GLint stride;
        GLint buffer;
        void* pointer;
    } savedAttr[2]{};

    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTex);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrayBuf);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prevElemBuf);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevUnpack);
    glGetIntegerv(GL_VIEWPORT, prevVp);
    glGetIntegerv(GL_BLEND_SRC_RGB, &prevBlendSrcRgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &prevBlendDstRgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevBlendSrcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prevBlendDstA);
    glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);

    for (GLuint i = 0; i < 2; ++i) {
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED,
                            &savedAttr[i].enabled);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &savedAttr[i].size);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &savedAttr[i].type);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED,
                            &savedAttr[i].normalized);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_STRIDE,
                            &savedAttr[i].stride);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING,
                            &savedAttr[i].buffer);
        glGetVertexAttribPointerv(i, GL_VERTEX_ATTRIB_ARRAY_POINTER,
                                  &savedAttr[i].pointer);
    }

    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);

    guestViewSetHostBinding(true);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, sw, sh);

    const bool needUpload =
        g_ui.dirty ||
        g_overlayTexW[g_overlayTexIdx] != cw ||
        g_overlayTexH[g_overlayTexIdx] != ch;
    if (needUpload) {
        const uint64_t tPaint0 = armGetSystemTick();
        if (showPicker) {
            paintVisualPicker();
        } else if (showPanel) {
            paintFullPanel();
        } else {
            paintToastBanner();
        }
        const uint64_t tPaint1 = armGetSystemTick();

        // Ping-pong to the idle texture so Mesa never stalls in nouveau_bo_wait()!
        g_overlayTexIdx ^= 1;
        glBindTexture(GL_TEXTURE_2D, g_overlayTex[g_overlayTexIdx]);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (g_overlayTexW[g_overlayTexIdx] == cw &&
            g_overlayTexH[g_overlayTexIdx] == ch) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RGBA,
                            GL_UNSIGNED_BYTE, g_canvas.data());
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cw, ch, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, g_canvas.data());
            g_overlayTexW[g_overlayTexIdx] = cw;
            g_overlayTexH[g_overlayTexIdx] = ch;
        }
        const uint64_t tUp1 = armGetSystemTick();

        // Log concise diagnostic timing for the first 12 overlay repaints
        static int s_perfLogs = 0;
        if (s_perfLogs < 12) {
            ++s_perfLogs;
            const unsigned long long paintUs =
                armTicksToNs(tPaint1 - tPaint0) / 1000ULL;
            const unsigned long long upUs =
                armTicksToNs(tUp1 - tPaint1) / 1000ULL;
            char diag[192];
            std::snprintf(
                diag, sizeof(diag),
                "mode=%s tab=%d cat=%d paint_us=%llu upload_us=%llu glyphs=%u "
                "pack=%d cache=%d png=%d pending=%d",
                showPicker ? (g_ui.pickerMode == PickerMode::Cars ? "picker-cars" : "picker-tracks")
                           : (showPanel ? "panel" : "toast"),
                g_ui.activeTab, g_ui.pickerCat, paintUs, upUs,
                static_cast<unsigned>(g_glyphTableUsed),
                g_pickerFramePackHits, g_pickerFrameCacheHits,
                g_pickerFramePngLoads,
                (showPicker && g_pickerHasPendingThumbs) ? 1 : 0);
            appendGuestBootLine(kMoneyLogPath, "overlay-perf",
                                static_cast<unsigned long long>(s_perfLogs),
                                paintUs + upUs, diag);
        }

        // Keep dirty=true only if custom SD-card PNG fallback thumbnails remain
        g_ui.dirty = (showPicker && g_pickerHasPendingThumbs);
    } else {
        glBindTexture(GL_TEXTURE_2D, g_overlayTex[g_overlayTexIdx]);
    }

    const GLint baseVert = showPicker ? 4 : (showPanel ? 0 : 8);
    glUseProgram(g_overlayProg);
    if (g_overlayUTexLoc >= 0) {
        glUniform1i(g_overlayUTexLoc, 0);
    }
    glBindBuffer(GL_ARRAY_BUFFER, g_overlayVbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16,
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16,
                          reinterpret_cast<const void*>(8));
    glDrawArrays(GL_TRIANGLE_STRIP, baseVert, 4);

    // Restore vertex attributes 0 & 1 completely.
    for (GLuint i = 0; i < 2; ++i) {
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(savedAttr[i].buffer));
        if (savedAttr[i].size >= 1 && savedAttr[i].size <= 4) {
            glVertexAttribPointer(
                i, savedAttr[i].size, static_cast<GLenum>(savedAttr[i].type),
                savedAttr[i].normalized ? GL_TRUE : GL_FALSE,
                savedAttr[i].stride, savedAttr[i].pointer);
        }
        if (savedAttr[i].enabled) {
            glEnableVertexAttribArray(i);
        } else {
            glDisableVertexAttribArray(i);
        }
    }

    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrayBuf));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(prevElemBuf));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glActiveTexture(static_cast<GLenum>(prevActiveTex));
    glPixelStorei(GL_UNPACK_ALIGNMENT, prevUnpack);
    glUseProgram(static_cast<GLuint>(prevProg));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    glBlendFuncSeparate(static_cast<GLenum>(prevBlendSrcRgb),
                        static_cast<GLenum>(prevBlendDstRgb),
                        static_cast<GLenum>(prevBlendSrcA),
                        static_cast<GLenum>(prevBlendDstA));
    glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2],
                prevColorMask[3]);
    if (hadScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (hadDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (hadCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (hadBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    guestViewSetHostBinding(false);
}

void releaseGuestMoneyOverlayGl() {
    clearPickerThumbCache();
    closeThumbPack();
    if (g_overlayVbo != 0) {
        glDeleteBuffers(1, &g_overlayVbo);
        g_overlayVbo = 0;
    }
    if (g_overlayTex[0] != 0 || g_overlayTex[1] != 0) {
        glDeleteTextures(2, g_overlayTex);
        g_overlayTex[0] = 0;
        g_overlayTex[1] = 0;
    }
    g_overlayTexW[0] = 0;
    g_overlayTexW[1] = 0;
    g_overlayTexH[0] = 0;
    g_overlayTexH[1] = 0;
    g_overlayTexIdx = 0;
    g_overlayUTexLoc = -1;
    if (g_overlayProg != 0) {
        glDeleteProgram(g_overlayProg);
        g_overlayProg = 0;
    }
    g_glReady = false;
    g_glAttempted = false;
    g_canvas.clear();
    releaseOverlayFont();
}

}  // namespace rr3
