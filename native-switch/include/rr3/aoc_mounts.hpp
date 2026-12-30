#pragma once

#include <cstddef>
#include <cstdint>

namespace rr3 {

// Base Application ID (0x0100AC50F00D8000) -> AddOnContent Base ID (0x0100AC50F00D9000).
// DLC slots 1..16 correspond to Title IDs 0x0100AC50F00D9001 .. 0x0100AC50F00D9010:
//   DLC 1 (9001): Stock RR3 HD Tracks (167 TOD tracks)
//   DLC 2 (9002): Stock RR3 HD Vehicles Part 1 (Classic)
//   DLC 3 (9003): Stock RR3 HD Vehicles Part 2 (Modern)
//   DLC 4 (9004): Stock RR3 HD Vehicles Part 3 (Latest + Wheels)
//   DLC 5 (9005): AC Cars Plugin Part 1
//   DLC 6 (9006): AC Cars Plugin Part 2 (242 cars total)
//   DLC 7 (9007): AC Tracks Plugin Part 1
//   DLC 8 (9008): AC Tracks Plugin Part 2
//   DLC 9 (9009): AC Tracks Plugin Part 3 (308 tracks total)
//   DLC 10..16  : Reserved for future plug-and-play car/track DLC packs!
constexpr uint64_t kAocBaseTitleId = 0x0100AC50F00D9000ULL;
constexpr int kMaxAocMounts = 16;

// Idempotently probe & mount all installed AddOnContent (DLC) NSPs into
// "aoc01:" .. "aoc16:" and build the fast O(log N) vehicle/track root index.
void aocMountsInit();

// Number of successfully mounted AOC DLC devices.
int aocMountedCount();

// Mount prefix without trailing slash, e.g. "aoc01:", for 0 <= index < aocMountedCount().
const char* aocMountPrefixAt(int index);

// Deterministic fingerprint mixing mounted AOC slot IDs and RomFS sizes.
uint64_t aocMountsFingerprint();

// Resolve the best embedded rr3data root ("romfs:/rr3data" or "aocNN:/rr3data")
// for a guest-relative path such as "files/.depot/Tracks/..." or
// "files/.depot/vehicles/2018_porsche_911_gt2_rs/...".
const char* aocResolveEmbeddedDataRoot(const char* relative);

}  // namespace rr3
