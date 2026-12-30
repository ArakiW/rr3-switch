#pragma once

// Non-destructive read-time VFS hot-patch overlay (inspired by tlou-nx edits.bin).
//
// Format: "RR3E" v1 (little-endian), loaded once from
//   sdmc:/switch/rr3-native-rehost/edits.bin
//
// Allows iterating on vehicle textures (.dds.z), models (.m3g), shaders, UI XML,
// and config files without repacking multi-GB DLC NSPs or mutating read-only
// RomFS volumes. When edits.bin is absent, editsBinActive() is false and every
// VFS read path pays a single predicted-not-taken branch (~0 ns).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rr3 {

constexpr uint32_t kEditsBinMagic = 0x45335252u; // "RR3E" little-endian
constexpr uint32_t kEditsBinVersion = 1u;
constexpr uint32_t kEditsBinMaxBytes = 32u * 1024u * 1024u; // 32 MiB cap
constexpr uint32_t kEditsBinMaxEntries = 4096u;

constexpr uint32_t kEditFlagReplaceFile = 1u << 0;
constexpr uint32_t kEditFlagVerifyExpectCrc = 1u << 1;

struct EditsBinHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t entryCount;
    uint32_t flags;
    uint32_t payloadCrc32;
    uint32_t totalBytes;
    uint64_t reserved;
};
static_assert(sizeof(EditsBinHeader) == 32, "EditsBinHeader must be 32 bytes");

struct EditsBinEntry {
    uint64_t pathHash;
    uint32_t pathOffset;
    uint32_t pathLength;
    uint64_t fileOffset;
    uint32_t dataOffset;
    uint32_t dataLength;
    uint32_t expectCrc32;
    uint32_t entryFlags;
};
static_assert(sizeof(EditsBinEntry) == 40, "EditsBinEntry must be 40 bytes");

inline uint32_t editsBinCrc32(const void* data, size_t len, uint32_t seed = 0u) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t crc = ~seed;
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-(static_cast<int32_t>(crc & 1u)));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

inline uint64_t editsBinFnv1a64(const char* text, size_t len) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(text[i]);
        h *= 1099511628211ull;
    }
    return h;
}

// Canonicalizes any guest/host path spelling into a lowercase forward-slash
// relative path suitable for matching edits.bin entries:
//   "rr3veh0:/files/.depot/vehicles/foo.dds.z"   -> "files/.depot/vehicles/foo.dds.z"
//   "/data/data/com.ea.games.r3_row/files/a.txt" -> "files/a.txt"
//   ".depot/vehicles/foo.dds.z"                  -> "files/.depot/vehicles/foo.dds.z"
//   "sdmc:/switch/rr3-native-rehost/doc/save"    -> "doc/save"
inline size_t normalizeEditsPath(const char* raw, char* out, size_t cap) {
    if (out == nullptr || cap == 0u) return 0u;
    out[0] = '\0';
    if (raw == nullptr || raw[0] == '\0') return 0u;

    char tmp[512];
    size_t n = 0u;
    bool prevSlash = false;
    for (const char* p = raw; *p != '\0' && n + 1u < sizeof(tmp); ++p) {
        char c = *p;
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '/') {
            if (prevSlash) continue;
            prevSlash = true;
        } else {
            prevSlash = false;
        }
        tmp[n++] = c;
    }
    tmp[n] = '\0';

    const char* start = tmp;
    bool prependFiles = false;

    if (const char* filesPos = std::strstr(tmp, "/files/")) {
        start = filesPos + 1; // "files/..."
    } else if (std::strncmp(tmp, "files/", 6) == 0) {
        start = tmp;
    } else if (const char* depotPos = std::strstr(tmp, "/.depot/")) {
        start = depotPos + 1; // ".depot/..." -> prepend "files/"
        prependFiles = true;
    } else if (std::strncmp(tmp, ".depot/", 7) == 0) {
        start = tmp;
        prependFiles = true;
    } else if (const char* docPos = std::strstr(tmp, "/doc/")) {
        start = docPos + 1; // "doc/..."
    } else if (std::strncmp(tmp, "doc/", 4) == 0) {
        start = tmp;
    } else {
        if (const char* colon = std::strstr(start, ":/")) {
            start = colon + 2;
        }
        while (*start == '/') ++start;
        constexpr const char* kSwitchPrefix = "switch/rr3-native-rehost/";
        const size_t prefixLen = std::strlen(kSwitchPrefix);
        if (std::strncmp(start, kSwitchPrefix, prefixLen) == 0) {
            start += prefixLen;
        }
    }

    size_t outLen = 0u;
    if (prependFiles) {
        constexpr const char* kPrefix = "files/";
        for (size_t i = 0; i < 6u && outLen + 1u < cap; ++i) {
            out[outLen++] = kPrefix[i];
        }
    }
    while (*start != '\0' && outLen + 1u < cap) {
        out[outLen++] = *start++;
    }
    out[outLen] = '\0';
    return outLen;
}

class EditsBinOverlay {
public:
    EditsBinOverlay() = default;
    ~EditsBinOverlay() { unload(); }

    EditsBinOverlay(const EditsBinOverlay&) = delete;
    EditsBinOverlay& operator=(const EditsBinOverlay&) = delete;

    void unload() {
        std::free(m_blob);
        m_blob = nullptr;
        m_blobSize = 0u;
        m_entries = nullptr;
        m_entryCount = 0u;
        m_payloadCrc32 = 0u;
        m_active = false;
    }

    bool loadFromMemory(const uint8_t* data, size_t size, const char** errOut = nullptr) {
        unload();
        auto fail = [&](const char* reason) -> bool {
            if (errOut) *errOut = reason;
            unload();
            return false;
        };
        if (data == nullptr || size < sizeof(EditsBinHeader)) {
            return fail("too-small");
        }
        if (size > kEditsBinMaxBytes) {
            return fail("exceeds-32mib-cap");
        }

        EditsBinHeader hdr{};
        std::memcpy(&hdr, data, sizeof(hdr));
        if (hdr.magic != kEditsBinMagic) {
            return fail("bad-magic");
        }
        if (hdr.version != kEditsBinVersion) {
            return fail("unsupported-version");
        }
        if (hdr.totalBytes != size) {
            return fail("size-mismatch");
        }
        if (hdr.entryCount == 0u || hdr.entryCount > kEditsBinMaxEntries) {
            return fail("invalid-entry-count");
        }
        const size_t tableEnd = sizeof(EditsBinHeader) +
                                static_cast<size_t>(hdr.entryCount) * sizeof(EditsBinEntry);
        if (tableEnd > size) {
            return fail("truncated-entry-table");
        }
        const uint32_t actualCrc = editsBinCrc32(data + sizeof(EditsBinHeader),
                                                 size - sizeof(EditsBinHeader));
        if (actualCrc != hdr.payloadCrc32) {
            return fail("crc32-mismatch");
        }

        auto* copy = static_cast<uint8_t*>(std::malloc(size));
        if (copy == nullptr) {
            return fail("oom");
        }
        std::memcpy(copy, data, size);
        const auto* entries = reinterpret_cast<const EditsBinEntry*>(copy + sizeof(EditsBinHeader));

        // Validate every entry's path and data bounds eagerly so runtime reads
        // never need defensive heap checks or risk out-of-bounds access.
        for (uint32_t i = 0; i < hdr.entryCount; ++i) {
            const EditsBinEntry& e = entries[i];
            if (e.pathLength == 0u || e.pathLength >= 512u ||
                static_cast<size_t>(e.pathOffset) + e.pathLength + 1u > size) {
                std::free(copy);
                return fail("invalid-path-bounds");
            }
            if (copy[e.pathOffset + e.pathLength] != '\0') {
                std::free(copy);
                return fail("unterminated-path");
            }
            if (static_cast<size_t>(e.dataOffset) + e.dataLength > size) {
                std::free(copy);
                return fail("invalid-data-bounds");
            }
            const char* p = reinterpret_cast<const char*>(copy + e.pathOffset);
            if (editsBinFnv1a64(p, e.pathLength) != e.pathHash) {
                std::free(copy);
                return fail("path-hash-mismatch");
            }
        }

        m_blob = copy;
        m_blobSize = size;
        m_entries = entries;
        m_entryCount = hdr.entryCount;
        m_payloadCrc32 = hdr.payloadCrc32;
        m_active = true;
        if (errOut) *errOut = "ok";
        return true;
    }

    bool loadFromFile(const char* filePath, const char** errOut = nullptr) {
        unload();
        if (filePath == nullptr || filePath[0] == '\0') {
            if (errOut) *errOut = "empty-path";
            return false;
        }
        std::FILE* fp = std::fopen(filePath, "rb");
        if (fp == nullptr) {
            if (errOut) *errOut = "not-found";
            return false;
        }
        if (std::fseek(fp, 0, SEEK_END) != 0) {
            std::fclose(fp);
            if (errOut) *errOut = "seek-failed";
            return false;
        }
        const long fsize = std::ftell(fp);
        if (fsize <= 0 || static_cast<uint64_t>(fsize) > kEditsBinMaxBytes) {
            std::fclose(fp);
            if (errOut) *errOut = (fsize <= 0) ? "empty-file" : "exceeds-32mib-cap";
            return false;
        }
        std::rewind(fp);
        auto* raw = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(fsize)));
        if (raw == nullptr) {
            std::fclose(fp);
            if (errOut) *errOut = "oom";
            return false;
        }
        const size_t got = std::fread(raw, 1, static_cast<size_t>(fsize), fp);
        std::fclose(fp);
        if (got != static_cast<size_t>(fsize)) {
            std::free(raw);
            if (errOut) *errOut = "short-read";
            return false;
        }
        const bool ok = loadFromMemory(raw, got, errOut);
        std::free(raw);
        return ok;
    }

    bool active() const { return m_active; }
    uint32_t entryCount() const { return m_entryCount; }
    size_t blobSize() const { return m_blobSize; }
    uint32_t payloadCrc32() const { return m_payloadCrc32; }

    bool hasOverlayForPath(const char* rawPath) const {
        if (!m_active || rawPath == nullptr) return false;
        char norm[512];
        const size_t normLen = normalizeEditsPath(rawPath, norm, sizeof(norm));
        if (normLen == 0u) return false;
        const uint64_t h = editsBinFnv1a64(norm, normLen);
        for (uint32_t i = 0; i < m_entryCount; ++i) {
            if (entryMatches(m_entries[i], h, norm, normLen)) {
                return true;
            }
        }
        return false;
    }

    // Finds a full-file replacement entry (`kEditFlagReplaceFile`) for `rawPath`.
    // Returns pointer into the immutable overlay blob and its byte size.
    bool findReplacement(const char* rawPath, const uint8_t** dataOut, size_t* sizeOut) const {
        if (!m_active || rawPath == nullptr) return false;
        char norm[512];
        const size_t normLen = normalizeEditsPath(rawPath, norm, sizeof(norm));
        if (normLen == 0u) return false;
        const uint64_t h = editsBinFnv1a64(norm, normLen);
        // Last matching replacement wins so later patches override earlier ones.
        const EditsBinEntry* match = nullptr;
        for (uint32_t i = 0; i < m_entryCount; ++i) {
            const EditsBinEntry& e = m_entries[i];
            if ((e.entryFlags & kEditFlagReplaceFile) != 0u &&
                entryMatches(e, h, norm, normLen)) {
                match = &e;
            }
        }
        if (match == nullptr) return false;
        if (dataOut) *dataOut = m_blob + match->dataOffset;
        if (sizeOut) *sizeOut = match->dataLength;
        return true;
    }

    // Applies all matching in-place byte-range hunks (non-ReplaceFile) that
    // overlap [windowOffset, windowOffset + windowLen) in `buffer`.
    // Returns total bytes patched across all matching hunks.
    size_t applyPatches(const char* rawPath, uint64_t windowOffset,
                        void* buffer, size_t windowLen,
                        uint32_t* skippedCrcMismatchOut = nullptr) const {
        if (skippedCrcMismatchOut) *skippedCrcMismatchOut = 0u;
        if (!m_active || rawPath == nullptr || buffer == nullptr || windowLen == 0u) {
            return 0u;
        }
        char norm[512];
        const size_t normLen = normalizeEditsPath(rawPath, norm, sizeof(norm));
        if (normLen == 0u) return 0u;
        const uint64_t h = editsBinFnv1a64(norm, normLen);
        const uint64_t winEnd = windowOffset + windowLen;
        auto* dst = static_cast<uint8_t*>(buffer);
        size_t totalPatched = 0u;

        for (uint32_t i = 0; i < m_entryCount; ++i) {
            const EditsBinEntry& e = m_entries[i];
            if ((e.entryFlags & kEditFlagReplaceFile) != 0u) continue;
            if (e.dataLength == 0u || !entryMatches(e, h, norm, normLen)) continue;

            const uint64_t patchStart = e.fileOffset;
            const uint64_t patchEnd = patchStart + e.dataLength;
            const uint64_t ovStart = std::max(windowOffset, patchStart);
            const uint64_t ovEnd = std::min(winEnd, patchEnd);
            if (ovStart >= ovEnd) continue;

            // Optional safety guard: verify expected CRC32 when the entire hunk
            // lies inside the loaded window.
            if ((e.entryFlags & kEditFlagVerifyExpectCrc) != 0u) {
                if (patchStart < windowOffset || patchEnd > winEnd) {
                    // Partial window cannot verify full hunk CRC: refuse to corrupt.
                    if (skippedCrcMismatchOut) ++(*skippedCrcMismatchOut);
                    continue;
                }
                const uint32_t curCrc = editsBinCrc32(dst + (patchStart - windowOffset),
                                                      e.dataLength);
                if (curCrc != e.expectCrc32) {
                    if (skippedCrcMismatchOut) ++(*skippedCrcMismatchOut);
                    continue;
                }
            }

            const size_t copyLen = static_cast<size_t>(ovEnd - ovStart);
            const size_t dstOff = static_cast<size_t>(ovStart - windowOffset);
            const size_t srcOff = static_cast<size_t>(ovStart - patchStart);
            std::memcpy(dst + dstOff, m_blob + e.dataOffset + srcOff, copyLen);
            totalPatched += copyLen;
        }
        return totalPatched;
    }

private:
    bool entryMatches(const EditsBinEntry& e, uint64_t hash,
                      const char* norm, size_t normLen) const {
        if (e.pathHash != hash || e.pathLength != normLen) return false;
        return std::memcmp(m_blob + e.pathOffset, norm, normLen) == 0;
    }

    uint8_t* m_blob{nullptr};
    size_t m_blobSize{0u};
    const EditsBinEntry* m_entries{nullptr};
    uint32_t m_entryCount{0u};
    uint32_t m_payloadCrc32{0u};
    bool m_active{false};
};

} // namespace rr3
