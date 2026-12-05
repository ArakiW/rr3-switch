#include "rr3/guest_currency.hpp"

#include "rr3/elf_preflight.hpp"
#include "rr3/gfx_backend.hpp"
#include "rr3/guest_filesystem.hpp"
#include "rr3/guest_view_trace.hpp"
#include "rr3/player_name_patch.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/switch_platform.hpp"
#include "rr3/ui_control_probe.hpp"

#include <GLES2/gl2.h>
#include <switch.h>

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

// ---------------------------------------------------------------------------
// Crisp 8x8 ASCII bitmap font (32..126), MSB on the left.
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

// Note: bit 0 is leftmost pixel in the classic font8x8_basic table above!
// Verify: '1' = {0x0C, 0x0E, 0x0C, ...} -> bits 2,3 and bit 1 (serif on left) => LSB = left!

constexpr int kPanelW = 680;
constexpr int kPanelH = 484;
constexpr int kToastW = 500;
constexpr int kToastH = 54;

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

    int activeTab{0};    // 0=Currency Editor, 1=Switch Platform Settings
    int selectedRow{0};  // Currency: 0=R$, 1=Gold, 2=M$, 3=ResetDaily, 4=MaxPreset, 5=ApplySave
    int switchRow{0};    // Switch: 0=Rumble, 1=Gyro, 2=GyroSens, 3=GyroInvert, 4=Res, 5=Graphics, 6=CasSharpen, 7=PlayerName, 8=TestRumble, 9=DismissTutorial, 10=ResetSave
    int stepIndex{3};    // default: 1M R$, 10K Gold, 1M M$
    bool resetSaveArmed{false};
    int resetExitCountdown{0};

    int64_t liveRs{0};
    int64_t liveGold{0};
    int64_t liveMs{0};

    int64_t editRs{0};
    int64_t editGold{0};
    int64_t editMs{0};
    bool resetMsDaily{false};

    char statusMsg[96]{};
    bool statusIsError{false};
    int toastFramesRemaining{0};
    char toastMsg[96]{};

    uint64_t prevButtons{0};
    int repeatDirV{0};
    int repeatDirH{0};
    int repeatFramesV{0};
    int repeatFramesH{0};
};

OverlayState g_ui{};

// GL resources
GLuint g_overlayProg = 0;
GLuint g_overlayTex = 0;
GLuint g_overlayVbo = 0;
int g_texW = 0;
int g_texH = 0;
bool g_glAttempted = false;
bool g_glReady = false;
std::vector<uint32_t> g_canvas;

inline uint32_t rgbaPack(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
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

void drawText(uint32_t* buf, int cw, int ch, int x, int y, const char* s,
              int scale, uint32_t color, uint32_t shadow = 0) {
    if (s == nullptr) return;
    const int adv = 8 * scale;
    for (int i = 0; s[i] != '\0'; ++i) {
        drawCharScaled(buf, cw, ch, x + i * adv, y, s[i], scale, color, shadow);
    }
}

void drawTextRight(uint32_t* buf, int cw, int ch, int rightX, int y,
                   const char* s, int scale, uint32_t color,
                   uint32_t shadow = 0) {
    if (s == nullptr) return;
    const int w = static_cast<int>(std::strlen(s)) * 8 * scale;
    drawText(buf, cw, ch, rightX - w, y, s, scale, color, shadow);
}

void paintFullPanel() {
    g_canvas.assign(static_cast<size_t>(kPanelW) * kPanelH,
                    rgbaPack(12, 16, 26, 238));
    uint32_t* buf = g_canvas.data();
    const uint32_t shadow = rgbaPack(0, 0, 0, 190);
    const uint32_t borderCol = rgbaPack(240, 185, 50, 255);
    const uint32_t headerBg = rgbaPack(24, 34, 54, 250);
    const uint32_t accentGold = rgbaPack(255, 208, 64, 255);
    const uint32_t accentCyan = rgbaPack(96, 215, 255, 255);
    const uint32_t accentGreen = rgbaPack(92, 232, 130, 255);
    const uint32_t accentRed = rgbaPack(255, 110, 110, 255);
    const uint32_t textWhite = rgbaPack(244, 247, 255, 255);
    const uint32_t textDim = rgbaPack(165, 180, 205, 255);
    const uint32_t rowBg = rgbaPack(22, 29, 44, 235);
    const uint32_t rowSelBg = rgbaPack(36, 86, 156, 245);

    drawBorder(buf, kPanelW, kPanelH, 0, 0, kPanelW, kPanelH, 3, borderCol);
    fillRect(buf, kPanelW, kPanelH, 3, 3, kPanelW - 6, 52, headerBg);
    fillRect(buf, kPanelW, kPanelH, 3, 55, kPanelW - 6, 2, borderCol);

    // Header tabs: [CURRENCY] and [SWITCH]
    const bool tabCur = (g_ui.activeTab == 0);
    const bool tabSw = (g_ui.activeTab == 1);
    fillRect(buf, kPanelW, kPanelH, 16, 10, 210, 36,
             tabCur ? rgbaPack(48, 86, 152, 250) : rgbaPack(18, 26, 42, 220));
    drawBorder(buf, kPanelW, kPanelH, 16, 10, 210, 36, tabCur ? 2 : 1,
               tabCur ? accentGold : textDim);
    drawText(buf, kPanelW, kPanelH, 38, 20, "1:CURRENCY", 2,
             tabCur ? accentGold : textDim, shadow);

    fillRect(buf, kPanelW, kPanelH, 238, 10, 196, 36,
             tabSw ? rgbaPack(28, 96, 128, 250) : rgbaPack(18, 26, 42, 220));
    drawBorder(buf, kPanelW, kPanelH, 238, 10, 196, 36, tabSw ? 2 : 1,
               tabSw ? accentCyan : textDim);
    drawText(buf, kPanelW, kPanelH, 260, 20, "2:SWITCH", 2,
             tabSw ? accentCyan : textDim, shadow);

    drawTextRight(buf, kPanelW, kPanelH, kPanelW - 20, 20, "L/R:TAB", 2,
                  accentCyan, shadow);

    const int rowY[6] = {72, 122, 172, 224, 268, 312};
    const int rowH[6] = {44, 44, 44, 36, 36, 40};

    if (tabSw) {
        const platform::SwitchSettings& s = switchPlatformSettings();
        const int swRowY[11] = {60, 93, 126, 159, 192, 225, 258, 291, 324, 357, 390};
        const int swRowH[11] = {30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30};
        auto drawSettingRow = [&](int idx, const char* label, const char* val,
                                  uint32_t valCol, const char* subTag,
                                  bool showArrows) {
            const bool sel = (g_ui.switchRow == idx);
            const int y = swRowY[idx];
            const int h = swRowH[idx];
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, h,
                     sel ? rowSelBg : rowBg);
            if (sel) {
                fillRect(buf, kPanelW, kPanelH, 16, y, 6, h, accentCyan);
                drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, h, 1,
                           accentCyan);
            }
            const int ty = y + (h - 16) / 2;
            drawText(buf, kPanelW, kPanelH, 32, ty, label, 2, textWhite, shadow);
            char valBuf[64]{};
            if (sel && showArrows) {
                std::snprintf(valBuf, sizeof(valBuf), "< %s >", val);
            } else if (sel) {
                std::snprintf(valBuf, sizeof(valBuf), "[ %s ]", val);
            } else {
                std::snprintf(valBuf, sizeof(valBuf), "  %s  ", val);
            }
            drawTextRight(buf, kPanelW, kPanelH,
                          subTag != nullptr ? (kPanelW - 140) : (kPanelW - 26),
                          ty, valBuf, 2, valCol, shadow);
            if (subTag != nullptr) {
                drawTextRight(buf, kPanelW, kPanelH, kPanelW - 26, ty + 4,
                              subTag, 1, textDim, shadow);
            }
        };

        drawSettingRow(0, "HD RUMBLE",
                       platform::rumbleLevelDisplayName(s.rumbleLevel),
                       s.rumbleLevel == platform::RumbleLevel::Off ? textDim
                                                                   : accentGreen,
                       "LIVE", true);
        drawSettingRow(1, "GYRO STEER", s.gyroEnabled ? "ON" : "OFF",
                       s.gyroEnabled ? accentGreen : textDim, "SIXAXIS", true);
        char sensBuf[24]{};
        std::snprintf(sensBuf, sizeof(sensBuf), "%d%%", s.gyroSensitivityPct);
        drawSettingRow(2, "GYRO SENS", sensBuf, accentGold, "40-200%", true);
        drawSettingRow(3, "GYRO INVERT", s.gyroInvert ? "ON" : "OFF",
                       s.gyroInvert ? accentGold : textDim, nullptr, true);
        char nowRes[32]{};
        std::snprintf(nowRes, sizeof(nowRes), "%dx%d",
                      gfxRealSurfaceWidth(), gfxRealSurfaceHeight());
        drawSettingRow(4, "RES MODE",
                       platform::resolutionModeDisplayName(s.resolutionMode),
                       accentCyan, nowRes, true);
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
                ? "EXP:NEXT RUN"
                : "NEXT RUN";
        drawSettingRow(5, "GRAPHICS",
                       platform::graphicsPresetDisplayName(s.graphicsPreset),
                       gfxCol, gfxTag, true);
        const uint32_t casCol =
            s.casSharpen == platform::CasSharpenLevel::High
                ? accentGold
                : (s.casSharpen == platform::CasSharpenLevel::Low ? accentGreen
                                                                  : textDim);
        drawSettingRow(6, "SHARPEN (CAS)",
                       platform::casSharpenDisplayName(s.casSharpen),
                       casCol, "LIVE", true);
        char namePreview[32]{};
        platform::formatPlayerNameAsciiPreview(
            s.playerName, namePreview, sizeof(namePreview));
        drawSettingRow(7, "PLAYER NAME", namePreview,
                       s.playerName[0] != '\0' ? accentGold : textDim,
                       "A:EDIT X:CLR", false);

        // Row 8: Test HD Rumble Pulse button
        {
            const bool sel = (g_ui.switchRow == 8);
            const int y = swRowY[8];
            const uint32_t btnBg = sel ? rgbaPack(28, 128, 152, 250)
                                       : rgbaPack(20, 74, 96, 240);
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, swRowH[8], btnBg);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, swRowH[8],
                       sel ? 2 : 1, sel ? accentGold : accentCyan);
            drawText(buf, kPanelW, kPanelH, 160, y + 7,
                     "TEST HD RUMBLE PULSE", 2, textWhite, shadow);
        }

        // Row 9: Dismiss stuck tutorial overlay / red-glove callout (manual unstuck)
        {
            const bool sel = (g_ui.switchRow == 9);
            const int y = swRowY[9];
            const uint32_t btnBg = sel ? rgbaPack(146, 104, 24, 250)
                                       : rgbaPack(86, 62, 18, 238);
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, swRowH[9], btnBg);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, swRowH[9],
                       sel ? 2 : 1, sel ? accentGold : rgbaPack(220, 170, 56, 255));
            drawText(buf, kPanelW, kPanelH, 118, y + 7,
                     "DISMISS TUTORIAL (UNSTUCK)", 2, textWhite, shadow);
        }

        // Row 10: One-click Save Reset (with auto-backup & 2-step confirmation)
        {
            const bool sel = (g_ui.switchRow == 10);
            const int y = swRowY[10];
            const bool done = (g_ui.resetExitCountdown > 0);
            const bool armed = g_ui.resetSaveArmed;
            const uint32_t btnBg = done
                                       ? rgbaPack(28, 126, 72, 252)
                                       : (armed ? rgbaPack(184, 34, 42, 255)
                                                : (sel ? rgbaPack(126, 36, 44, 248)
                                                       : rgbaPack(72, 24, 30, 238)));
            const uint32_t btnBorder = done
                                           ? accentGreen
                                           : (armed ? accentGold
                                                    : (sel ? accentGold : accentRed));
            fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, swRowH[10], btnBg);
            drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, swRowH[10],
                       (sel || armed) ? 2 : 1, btnBorder);
            const char* btnLabel =
                done ? "SAVE RESET DONE - EXITING..."
                     : (armed ? "PRESS A AGAIN TO WIPE SAVE!"
                              : "RESET SAVE (NEW GAME + BACKUP)");
            drawText(buf, kPanelW, kPanelH, armed ? 112 : 96, y + 7,
                     btnLabel, 2, textWhite, shadow);
        }

        if (g_ui.statusMsg[0] != '\0') {
            drawText(buf, kPanelW, kPanelH, 22, 426, g_ui.statusMsg, 2,
                     g_ui.statusIsError ? accentRed : accentGreen, shadow);
        } else {
            drawText(buf, kPanelW, kPanelH, 22, 428,
                     hdVehiclesPackMounted()
                         ? "AUTO-SAVED rr3-switch.conf | HD CAR TEXTURE PACK: ACTIVE (rr3hd)"
                         : "AUTO-SAVED TO rr3-switch.conf (RESET BACKS UP TO save/reset-backup)",
                     1, hdVehiclesPackMounted() ? accentGreen : textDim, shadow);
        }
        drawText(buf, kPanelW, kPanelH, 20, 456,
                 "LT/RT:Adj  A:Confirm  X:ClrName  B:Close", 2, textDim, shadow);
        return;
    }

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
        drawText(buf, kPanelW, kPanelH, 32, y + 14, label, 2, tagCol, shadow);

        char numStr[40]{};
        currency::formatWithCommas(editVal, numStr, sizeof(numStr));
        char valBuf[64]{};
        if (sel) {
            std::snprintf(valBuf, sizeof(valBuf), "< %s >", numStr);
        } else {
            std::snprintf(valBuf, sizeof(valBuf), "  %s  ", numStr);
        }
        drawTextRight(buf, kPanelW, kPanelH, kPanelW - 140, y + 14, valBuf, 2,
                      textWhite, shadow);

        if (editVal != liveVal) {
            char diffNum[40]{};
            const int64_t diff = editVal - liveVal;
            currency::formatWithCommas(diff < 0 ? -diff : diff, diffNum,
                                       sizeof(diffNum));
            char diffStr[48]{};
            std::snprintf(diffStr, sizeof(diffStr), "%c%s",
                          diff >= 0 ? '+' : '-', diffNum);
            drawTextRight(buf, kPanelW, kPanelH, kPanelW - 26, y + 18, diffStr,
                          1, diff >= 0 ? accentGreen : accentRed, shadow);
        } else {
            char stepStr[24]{};
            std::snprintf(stepStr, sizeof(stepStr), "STEP %s", stepLabel);
            drawTextRight(buf, kPanelW, kPanelH, kPanelW - 26, y + 18, stepStr,
                          1, sel ? accentGold : textDim, shadow);
        }
    };

    drawCurrencyRow(0, "R$   CASH", textWhite, g_ui.editRs, g_ui.liveRs,
                    kRsStepLabels[g_ui.stepIndex]);
    drawCurrencyRow(1, "GOLD (GC)", accentGold, g_ui.editGold, g_ui.liveGold,
                    kGoldStepLabels[g_ui.stepIndex]);
    drawCurrencyRow(2, "M$  MOTOR", accentCyan, g_ui.editMs, g_ui.liveMs,
                    kMsStepLabels[g_ui.stepIndex]);

    // Row 3: Reset M$ Daily Cap
    {
        const bool sel = (g_ui.selectedRow == 3);
        const int y = rowY[3];
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[3],
                 sel ? rowSelBg : rowBg);
        if (sel) {
            fillRect(buf, kPanelW, kPanelH, 16, y, 6, rowH[3], accentGold);
        }
        drawText(buf, kPanelW, kPanelH, 32, y + 10, "RESET M$ DAILY CAP", 2,
                 textWhite, shadow);
        drawTextRight(buf, kPanelW, kPanelH, kPanelW - 28, y + 10,
                      g_ui.resetMsDaily ? "[ ON  ]" : "[ OFF ]", 2,
                      g_ui.resetMsDaily ? accentGreen : textDim, shadow);
    }

    // Row 4: Max Preset
    {
        const bool sel = (g_ui.selectedRow == 4);
        const int y = rowY[4];
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[4],
                 sel ? rowSelBg : rowBg);
        if (sel) {
            fillRect(buf, kPanelW, kPanelH, 16, y, 6, rowH[4], accentGold);
        }
        drawText(buf, kPanelW, kPanelH, 32, y + 10,
                 "PRESET: 99M R$ / 99K GOLD / 5M M$", 2, accentGold, shadow);
    }

    // Row 5: Apply & Save
    {
        const bool sel = (g_ui.selectedRow == 5);
        const int y = rowY[5];
        const uint32_t btnBg = sel ? rgbaPack(30, 145, 76, 250)
                                   : rgbaPack(24, 92, 54, 240);
        fillRect(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[5], btnBg);
        drawBorder(buf, kPanelW, kPanelH, 16, y, kPanelW - 32, rowH[5],
                   sel ? 2 : 1, sel ? accentGold : accentGreen);
        drawText(buf, kPanelW, kPanelH, 136, y + 12,
                 "APPLY & SAVE TO PROFILE", 2, textWhite, shadow);
    }

    // Status line + controls legend
    if (g_ui.statusMsg[0] != '\0') {
        drawText(buf, kPanelW, kPanelH, 22, 426, g_ui.statusMsg, 2,
                 g_ui.statusIsError ? accentRed : accentGreen, shadow);
    } else {
        drawText(buf, kPanelW, kPanelH, 22, 428,
                 "UP/DN:Row  LT/RT:Edit  ZL/ZR:Step  X:Max  Y:Reset", 1,
                 textDim, shadow);
    }
    drawText(buf, kPanelW, kPanelH, 22, 456,
             "A:Apply & Save    B / L+R+MINUS:Close", 2, textDim, shadow);
}

void paintToastBanner() {
    g_canvas.assign(static_cast<size_t>(kToastW) * kToastH,
                    rgbaPack(14, 28, 22, 236));
    uint32_t* buf = g_canvas.data();
    drawBorder(buf, kToastW, kToastH, 0, 0, kToastW, kToastH, 2,
               rgbaPack(92, 232, 130, 255));
    drawText(buf, kToastW, kToastH, 18, 19, g_ui.toastMsg, 2,
             rgbaPack(235, 255, 240, 255), rgbaPack(0, 0, 0, 190));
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

    glGenTextures(1, &g_overlayTex);
    glBindTexture(GL_TEXTURE_2D, g_overlayTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenBuffers(1, &g_overlayVbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_overlayVbo);
    static const float kInitVerts[16] = {
        -0.5f, -0.5f, 0.f, 1.f,
         0.5f, -0.5f, 1.f, 1.f,
        -0.5f,  0.5f, 0.f, 0.f,
         0.5f,  0.5f, 1.f, 0.f,
    };
    glBufferData(GL_ARRAY_BUFFER, sizeof(kInitVerts), kInitVerts,
                 GL_DYNAMIC_DRAW);

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevBuf));
    glUseProgram(static_cast<GLuint>(prevProg));

    g_glReady = (g_overlayProg != 0 && g_overlayTex != 0 && g_overlayVbo != 0);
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
        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg), "%s",
                      saved ? "SAVED TO PROFILE!" : "APPLIED (AUTOSAVE PENDING)");
        std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg),
                      "MONEY SAVED TO PROFILE!");
        g_ui.toastFramesRemaining = 180;
    } else {
        g_ui.statusIsError = true;
        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                      "PROFILE NOT READY YET");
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
        std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg),
                      "RR3 MONEY UPDATED & SAVED!");
        g_ui.toastFramesRemaining = 240;
        g_ui.dirty = true;
    }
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
            // source=0, reason=3 bypasses M$ daily & wallet caps and fires
            // CurrencyAccount vtable[4] to refresh live HUD widgets immediately.
            volatile CurrencyAddResult res =
                addFn(reinterpret_cast<void*>(acct), want - cur, 0, 3);
            (void)res;
        } else if (want < cur) {
            // spendMode=0 clamps >= 0 and fires CurrencyAccount vtable[5].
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

    const int64_t afterRs =
        getBal(reinterpret_cast<const uint8_t*>(rsAcct) + 8);
    const int64_t afterGold =
        getBal(reinterpret_cast<const uint8_t*>(goldAcct) + 8);
    const int64_t afterMs =
        getBal(reinterpret_cast<const uint8_t*>(msAcct) + 8);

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

bool pumpGuestMoneyEditor(unsigned long long frame, void* padOpaque,
                          bool liveMenuReady) {
    ensureMemberNameHookInstalled();
    if (g_ui.resetExitCountdown > 0) {
        --g_ui.resetExitCountdown;
        if (g_ui.resetExitCountdown == 0) {
            requestSwitchPlatformExit();
        }
        return true;
    }
    if (liveMenuReady) {
        processOneShotSdConfig(frame);
        static bool s_loggedInitialSnap = false;
        if (!s_loggedInitialSnap) {
            CurrencySnapshot initSnap{};
            if (guestCurrencyReadSnapshot(&initSnap)) {
                s_loggedInitialSnap = true;
                char diag[192];
                std::snprintf(diag, sizeof(diag),
                              "frame=%llu rs=%lld gold=%lld ms=%lld",
                              frame, static_cast<long long>(initSnap.rs),
                              static_cast<long long>(initSnap.gold),
                              static_cast<long long>(initSnap.ms));
                appendGuestBootLine(kMoneyLogPath, "money-initial-balance",
                                    frame, 0, diag);
                flushGuestBootLog(kMoneyLogPath);
            }
        }
        if (g_ui.autoOpenArmed && frame >= g_ui.autoOpenFrame) {
            g_ui.autoOpenArmed = false;
            g_ui.open = true;
            g_ui.activeTab = g_ui.autoOpenTab;
            syncLiveBalancesIntoEditor();
            appendGuestBootLine(kMoneyLogPath, "money-overlay-open", frame, 1,
                                g_ui.activeTab == 1 ? "source=config tab=switch"
                                                    : "source=config tab=currency");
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

    // L + R + Minus toggles the Money Editor overlay (without conflicting with
    // the ZL + ZR + Plus + Minus quit combo).
    constexpr uint64_t kToggleCombo =
        HidNpadButton_L | HidNpadButton_R | HidNpadButton_Minus;
    const bool comboHeld = (held & kToggleCombo) == kToggleCombo &&
                           (held & HidNpadButton_Plus) == 0;
    if (comboHeld && !g_ui.comboWasHeld && liveMenuReady) {
        g_ui.open = !g_ui.open;
        g_ui.resetSaveArmed = false;
        if (g_ui.open) {
            syncLiveBalancesIntoEditor();
            appendGuestBootLine(kMoneyLogPath, "money-overlay-open", frame, 0,
                                "source=combo");
        } else {
            appendGuestBootLine(kMoneyLogPath, "money-overlay-close", frame, 0,
                                "source=combo");
        }
        g_ui.dirty = true;
    }
    g_ui.comboWasHeld = comboHeld;

    if (!g_ui.open) {
        return false;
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

    // L / R (without Minus) switches between Currency and Switch Settings tabs.
    if ((held & HidNpadButton_Minus) == 0) {
        if ((pressed & HidNpadButton_L) != 0 && g_ui.activeTab != 0) {
            g_ui.activeTab = 0;
            g_ui.resetSaveArmed = false;
            g_ui.statusMsg[0] = '\0';
            g_ui.dirty = true;
        } else if ((pressed & HidNpadButton_R) != 0 && g_ui.activeTab != 1) {
            g_ui.activeTab = 1;
            g_ui.resetSaveArmed = false;
            g_ui.statusMsg[0] = '\0';
            g_ui.dirty = true;
        }
    }

    if (g_ui.activeTab == 1) {
        if (stepV) {
            g_ui.switchRow = (g_ui.switchRow + dirV + 11) % 11;
            g_ui.resetSaveArmed = false;
            g_ui.statusMsg[0] = '\0';
            g_ui.dirty = true;
        }
        if (g_ui.switchRow == 7) {
            platform::SwitchSettings s = switchPlatformSettings();
            if ((pressed & HidNpadButton_A) != 0) {
                char editBuf[64]{};
                std::snprintf(editBuf, sizeof(editBuf), "%s", s.playerName);
                if (promptSwitchTextInput(
                        "Driver Profile Name",
                        "Blank + OK restores Guest default",
                        editBuf, sizeof(editBuf), 32)) {
                    std::snprintf(s.playerName, sizeof(s.playerName), "%s",
                                  editBuf);
                    updateSwitchPlatformSettings(s, true);
                    std::snprintf(
                        g_ui.statusMsg, sizeof(g_ui.statusMsg),
                        s.playerName[0] != '\0'
                            ? "NAME SAVED (RE-ENTER PROFILE)"
                            : "NAME RESET TO DEFAULT (GUEST)");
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
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "NAME RESET TO DEFAULT (GUEST)");
                g_ui.statusIsError = false;
                g_ui.dirty = true;
                appendGuestBootLine(kMoneyLogPath, "player-name-updated", frame,
                                    0, "len=0 source=clear");
            }
        }
        const int adjustDir = stepH ? dirH : (((pressed & HidNpadButton_A) != 0) ? 1 : 0);
        if (adjustDir != 0) {
            platform::SwitchSettings s = switchPlatformSettings();
            if (g_ui.switchRow == 0) {
                const int next = (static_cast<int>(s.rumbleLevel) + adjustDir + 4) % 4;
                s.rumbleLevel = static_cast<platform::RumbleLevel>(next);
                updateSwitchPlatformSettings(s, true);
                if (s.rumbleLevel != platform::RumbleLevel::Off) {
                    triggerSwitchRumblePulse(
                        pad, platform::rumbleLevelScale(s.rumbleLevel) * 0.7f, 8u);
                }
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "HD RUMBLE: %s (SAVED)",
                              platform::rumbleLevelDisplayName(s.rumbleLevel));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 1) {
                s.gyroEnabled = !s.gyroEnabled;
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "GYRO STEERING: %s (SAVED)",
                              s.gyroEnabled ? "ON" : "OFF");
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 2) {
                s.gyroSensitivityPct = platform::clampInt(
                    s.gyroSensitivityPct + adjustDir * 10, 40, 200);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "GYRO SENSITIVITY: %d%% (SAVED)",
                              s.gyroSensitivityPct);
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 3) {
                s.gyroInvert = !s.gyroInvert;
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "GYRO INVERT: %s (SAVED)",
                              s.gyroInvert ? "ON" : "OFF");
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 4) {
                const int next = (static_cast<int>(s.resolutionMode) + adjustDir + 3) % 3;
                s.resolutionMode = static_cast<platform::ResolutionMode>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "RES: %s (NEXT LAUNCH)",
                              platform::resolutionModeDisplayName(s.resolutionMode));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 5) {
                const int next =
                    (static_cast<int>(s.graphicsPreset) + adjustDir + 4) % 4;
                s.graphicsPreset = static_cast<platform::GraphicsPreset>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "GFX: %s (NEXT LAUNCH)",
                              platform::graphicsPresetDisplayName(
                                  s.graphicsPreset));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 6) {
                const int next =
                    (static_cast<int>(s.casSharpen) + adjustDir + 3) % 3;
                s.casSharpen = static_cast<platform::CasSharpenLevel>(next);
                updateSwitchPlatformSettings(s, true);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "CAS SHARPEN: %s (LIVE)",
                              platform::casSharpenDisplayName(s.casSharpen));
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 8 && (pressed & HidNpadButton_A) != 0) {
                const float scale =
                    s.rumbleLevel == platform::RumbleLevel::Off
                        ? 0.65f
                        : platform::rumbleLevelScale(s.rumbleLevel);
                triggerSwitchRumblePulse(pad, scale, 18u);
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              "HD RUMBLE TEST PULSE SENT!");
                g_ui.statusIsError = false;
                g_ui.dirty = true;
            } else if (g_ui.switchRow == 9 && (pressed & HidNpadButton_A) != 0) {
                const bool dismissed = dismissGuestTutorialSpotlight("manual-overlay");
                std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                              dismissed ? "TUTORIAL OVERLAY DISMISSED!"
                                        : "NO STUCK TUTORIAL OVERLAY ACTIVE");
                g_ui.statusIsError = false;
                g_ui.dirty = true;
                if (dismissed) {
                    g_ui.open = false;
                    g_ui.toastFramesRemaining = 120;
                    std::snprintf(g_ui.toastMsg, sizeof(g_ui.toastMsg),
                                  "TUTORIAL OVERLAY DISMISSED");
                }
            } else if (g_ui.switchRow == 10 && (pressed & HidNpadButton_A) != 0) {
                if (!g_ui.resetSaveArmed) {
                    g_ui.resetSaveArmed = true;
                    if (s.rumbleLevel != platform::RumbleLevel::Off) {
                        triggerSwitchRumblePulse(pad, 0.45f, 8u);
                    }
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  "PRESS A AGAIN TO RESET (BACKUP + EXIT)");
                    g_ui.statusIsError = true;
                    g_ui.dirty = true;
                } else {
                    const SaveResetReport rep = resetGuestSaveData();
                    g_ui.resetSaveArmed = false;
                    g_ui.resetExitCountdown = 75;
                    std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                                  "SAVE RESET (%u DEL, BACKUP OK) - EXITING",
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

    if (stepV) {
        g_ui.selectedRow = (g_ui.selectedRow + dirV + 6) % 6;
        g_ui.statusMsg[0] = '\0';
        g_ui.dirty = true;
    }

    if (stepH) {
        g_ui.statusMsg[0] = '\0';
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
        std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                      "PRESET LOADED - PRESS A TO SAVE");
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
            g_ui.editRs = currency::kPresetRs;
            g_ui.editGold = currency::kPresetGold;
            g_ui.editMs = currency::kPresetMs;
            g_ui.resetMsDaily = true;
            g_ui.statusIsError = false;
            std::snprintf(g_ui.statusMsg, sizeof(g_ui.statusMsg),
                          "PRESET LOADED - PRESS A TO SAVE");
            g_ui.selectedRow = 5;
            g_ui.dirty = true;
        } else {
            applyEditorChanges(frame);
        }
    }
    if ((pressed & HidNpadButton_B) != 0) {
        g_ui.open = false;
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

    const int sw = screenWidth > 0 ? screenWidth : 1280;
    const int sh = screenHeight > 0 ? screenHeight : 720;
    const int cw = showPanel ? kPanelW : kToastW;
    const int ch = showPanel ? kPanelH : kToastH;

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

    glBindTexture(GL_TEXTURE_2D, g_overlayTex);
    if (g_ui.dirty || g_texW != cw || g_texH != ch) {
        if (showPanel) {
            paintFullPanel();
        } else {
            paintToastBanner();
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cw, ch, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, g_canvas.data());
        g_texW = cw;
        g_texH = ch;
        g_ui.dirty = false;
    }

    // Keep the overlay identically proportioned in both 1280x720 Handheld and
    // 1920x1080 Docked modes by normalizing against virtual 1280x720 layout units.
    const float halfW = static_cast<float>(cw) / 1280.0f;
    const float halfH = static_cast<float>(ch) / 720.0f;
    const float x0 = -halfW;
    const float x1 = halfW;
    const float y1 = showPanel ? halfH : 0.94f;
    const float y0 = showPanel ? -halfH : (0.94f - 2.0f * halfH);
    const float verts[16] = {
        x0, y0, 0.f, 1.f,
        x1, y0, 1.f, 1.f,
        x0, y1, 0.f, 0.f,
        x1, y1, 1.f, 0.f,
    };

    glUseProgram(g_overlayProg);
    const GLint loc = glGetUniformLocation(g_overlayProg, "uTex");
    if (loc >= 0) {
        glUniform1i(loc, 0);
    }
    glBindBuffer(GL_ARRAY_BUFFER, g_overlayVbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(verts), verts);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16,
                          reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16,
                          reinterpret_cast<const void*>(8));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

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

    glPixelStorei(GL_UNPACK_ALIGNMENT, prevUnpack);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glActiveTexture(static_cast<GLenum>(prevActiveTex));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrayBuf));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(prevElemBuf));
    glUseProgram(static_cast<GLuint>(prevProg));
    glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2],
                prevColorMask[3]);
    glBlendFuncSeparate(static_cast<GLenum>(prevBlendSrcRgb),
                        static_cast<GLenum>(prevBlendDstRgb),
                        static_cast<GLenum>(prevBlendSrcA),
                        static_cast<GLenum>(prevBlendDstA));
    if (hadBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (hadScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (hadDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (hadCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
    guestViewSetHostBinding(false);
}

void releaseGuestMoneyOverlayGl() {
    if (g_overlayVbo != 0) {
        glDeleteBuffers(1, &g_overlayVbo);
        g_overlayVbo = 0;
    }
    if (g_overlayProg != 0) {
        glDeleteProgram(g_overlayProg);
        g_overlayProg = 0;
    }
    if (g_overlayTex != 0) {
        glDeleteTextures(1, &g_overlayTex);
        g_overlayTex = 0;
    }
    g_texW = 0;
    g_texH = 0;
    g_glReady = false;
    g_glAttempted = false;
    g_canvas.clear();
}

}  // namespace rr3
