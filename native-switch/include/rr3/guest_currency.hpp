#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rr3 {
namespace currency {

constexpr int64_t kMaxRs = 999999999LL;
constexpr int64_t kMaxGold = 9999999LL;
constexpr int64_t kMaxMs = 99999999LL;

constexpr int64_t kPresetRs = 99999999LL;
constexpr int64_t kPresetGold = 99999LL;
constexpr int64_t kPresetMs = 5000000LL;

struct MoneyConfig {
    bool hasRs{false};
    bool rsDelta{false};
    int64_t rsValue{0};

    bool hasGold{false};
    bool goldDelta{false};
    int64_t goldValue{0};

    bool hasMs{false};
    bool msDelta{false};
    int64_t msValue{0};

    bool resetMsDaily{false};
    bool applied{false};
    bool openOverlay{false};
    unsigned long long overlayFrame{0};
    int overlayTab{0};  // 0 = currency, 1 = switch settings

    bool hasAnyEdit() const {
        return hasRs || hasGold || hasMs || resetMsDaily;
    }
};

inline int64_t clampBalance(int64_t value, int64_t maxCap) {
    if (value < 0) return 0;
    if (value > maxCap) return maxCap;
    return value;
}

inline int64_t computeTargetBalance(int64_t current, int64_t value,
                                    bool isDelta, int64_t maxCap) {
    if (!isDelta) {
        return clampBalance(value, maxCap);
    }
    if (value > 0 && current > maxCap - value) {
        return maxCap;
    }
    if (value < 0 && current < -value) {
        return 0;
    }
    return clampBalance(current + value, maxCap);
}

inline bool parseSignedAmount(const char* raw, int64_t* outValue,
                              bool* outIsDelta) {
    if (raw == nullptr || outValue == nullptr || outIsDelta == nullptr) {
        return false;
    }
    while (*raw != '\0' && std::isspace(static_cast<unsigned char>(*raw))) {
        ++raw;
    }
    if (*raw == '\0') {
        return false;
    }
    bool isDelta = false;
    bool negative = false;
    if (*raw == '+') {
        isDelta = true;
        ++raw;
    } else if (*raw == '-') {
        isDelta = true;
        negative = true;
        ++raw;
    }
    if (!std::isdigit(static_cast<unsigned char>(*raw))) {
        return false;
    }
    uint64_t acc = 0;
    bool anyDigit = false;
    while (*raw != '\0') {
        const unsigned char ch = static_cast<unsigned char>(*raw);
        if (ch == ',' || ch == '_') {
            ++raw;
            continue;
        }
        if (std::isspace(ch) || ch == '#') {
            break;
        }
        if (!std::isdigit(ch)) {
            return false;
        }
        anyDigit = true;
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (acc > (900000000000000000ULL - digit) / 10ULL) {
            acc = 900000000000000000ULL;
        } else {
            acc = acc * 10ULL + digit;
        }
        ++raw;
    }
    if (!anyDigit) {
        return false;
    }
    const int64_t signedVal = negative ? -static_cast<int64_t>(acc)
                                       : static_cast<int64_t>(acc);
    *outValue = signedVal;
    *outIsDelta = isDelta;
    return true;
}

inline bool parseBoolFlag(const char* raw) {
    if (raw == nullptr) return false;
    while (*raw != '\0' && std::isspace(static_cast<unsigned char>(*raw))) {
        ++raw;
    }
    return raw[0] == '1' || raw[0] == 't' || raw[0] == 'T' ||
           raw[0] == 'y' || raw[0] == 'Y';
}

inline void parseMoneyConfigLine(const char* line, MoneyConfig& cfg) {
    if (line == nullptr) return;
    while (*line != '\0' && std::isspace(static_cast<unsigned char>(*line))) {
        ++line;
    }
    if (*line == '\0' || *line == '#' || *line == ';') {
        return;
    }
    const char* eq = std::strchr(line, '=');
    if (eq == nullptr || eq == line) {
        return;
    }
    char key[48]{};
    size_t keyLen = 0;
    for (const char* p = line; p < eq && keyLen + 1 < sizeof(key); ++p) {
        if (!std::isspace(static_cast<unsigned char>(*p))) {
            key[keyLen++] = static_cast<char>(
                std::tolower(static_cast<unsigned char>(*p)));
        }
    }
    key[keyLen] = '\0';
    const char* val = eq + 1;
    while (*val != '\0' && std::isspace(static_cast<unsigned char>(*val))) {
        ++val;
    }

    int64_t amount = 0;
    bool isDelta = false;
    if (std::strcmp(key, "rs") == 0 || std::strcmp(key, "r$") == 0 ||
        std::strcmp(key, "rdollars") == 0 || std::strcmp(key, "cash") == 0) {
        if (parseSignedAmount(val, &amount, &isDelta)) {
            cfg.hasRs = true;
            cfg.rsDelta = isDelta;
            cfg.rsValue = amount;
        }
    } else if (std::strcmp(key, "gold") == 0 || std::strcmp(key, "gc") == 0) {
        if (parseSignedAmount(val, &amount, &isDelta)) {
            cfg.hasGold = true;
            cfg.goldDelta = isDelta;
            cfg.goldValue = amount;
        }
    } else if (std::strcmp(key, "ms") == 0 || std::strcmp(key, "m$") == 0 ||
               std::strcmp(key, "mdollars") == 0) {
        if (parseSignedAmount(val, &amount, &isDelta)) {
            cfg.hasMs = true;
            cfg.msDelta = isDelta;
            cfg.msValue = amount;
        }
    } else if (std::strcmp(key, "reset_ms_daily") == 0 ||
               std::strcmp(key, "reset_daily") == 0) {
        cfg.resetMsDaily = parseBoolFlag(val);
    } else if (std::strcmp(key, "applied") == 0) {
        cfg.applied = parseBoolFlag(val);
    } else if (std::strcmp(key, "open_overlay") == 0) {
        cfg.openOverlay = parseBoolFlag(val);
    } else if (std::strcmp(key, "overlay_frame") == 0) {
        if (parseSignedAmount(val, &amount, &isDelta) && amount > 0) {
            cfg.overlayFrame = static_cast<unsigned long long>(amount);
        }
    } else if (std::strcmp(key, "overlay_tab") == 0) {
        if (val[0] == 's' || val[0] == 'S' || val[0] == '1') {
            cfg.overlayTab = 1;
        } else {
            cfg.overlayTab = 0;
        }
    }
}

inline void parseMoneyConfigText(const char* text, MoneyConfig& cfg) {
    if (text == nullptr) return;
    const char* cur = text;
    while (*cur != '\0') {
        const char* nl = std::strchr(cur, '\n');
        char buf[160]{};
        size_t len = (nl != nullptr) ? static_cast<size_t>(nl - cur)
                                     : std::strlen(cur);
        if (len >= sizeof(buf)) {
            len = sizeof(buf) - 1;
        }
        std::memcpy(buf, cur, len);
        buf[len] = '\0';
        parseMoneyConfigLine(buf, cfg);
        if (nl == nullptr) break;
        cur = nl + 1;
    }
}

inline void formatWithCommas(int64_t value, char* out, size_t cap) {
    if (out == nullptr || cap == 0) return;
    const bool neg = value < 0;
    const uint64_t mag = neg ? static_cast<uint64_t>(-(value + 1)) + 1ULL
                             : static_cast<uint64_t>(value);
    char raw[32]{};
    std::snprintf(raw, sizeof(raw), "%llu",
                  static_cast<unsigned long long>(mag));
    const size_t digits = std::strlen(raw);
    size_t pos = 0;
    if (neg && pos + 1 < cap) {
        out[pos++] = '-';
    }
    for (size_t i = 0; i < digits && pos + 1 < cap; ++i) {
        if (i > 0 && ((digits - i) % 3u) == 0u) {
            out[pos++] = ',';
            if (pos + 1 >= cap) break;
        }
        out[pos++] = raw[i];
    }
    out[pos] = '\0';
}

}  // namespace currency

struct CurrencySnapshot {
    bool valid{false};
    int64_t rs{0};
    int64_t gold{0};
    int64_t ms{0};
    uintptr_t profile{0};
    uintptr_t acctRs{0};
    uintptr_t acctGold{0};
    uintptr_t acctMs{0};
};

// Reads live R$, Gold, and M$ balances directly from RR3's PlayerProfile.
// Must be called on the guest render thread while GuestTlsScope is active.
bool guestCurrencyReadSnapshot(CurrencySnapshot* out);

// Applies exact target balances via RR3's native CurrencyAccount Add/Sub
// methods (immediately firing HUD update listeners) and commits immediately
// via SaveGameManager::MarkDirty + SaveGameManager::Update.
bool guestCurrencySetBalances(int64_t targetRs, int64_t targetGold,
                              int64_t targetMs, bool resetMsDaily,
                              CurrencySnapshot* afterOut, bool* savedOut);

// Returns true while the interactive in-game Money Editor overlay is open.
bool guestMoneyOverlayOpen();

// Pumps one-shot SD config (rr3-money.txt) and the L+R+Minus in-game Money
// Editor overlay on the guest render thread. Returns true if the overlay is
// open and consumed gamepad input this frame.
bool pumpGuestMoneyEditor(unsigned long long frame, void* padOpaque,
                          bool liveMenuReady);

// Renders the Money Editor overlay (or brief save toast) onto default FBO 0,
// cleanly saving and restoring all GL state.
void renderGuestMoneyOverlay(int screenWidth, int screenHeight);

// Releases GL resources allocated by the Money Editor overlay.
void releaseGuestMoneyOverlayGl();

}  // namespace rr3
