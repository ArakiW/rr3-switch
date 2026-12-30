#pragma once

#include <cstddef>
#include <cstdint>

namespace rr3 {

constexpr size_t kMaxInstalledMods = 512;

struct InstalledModInfo {
    bool isTrack{false};
    char id[64]{};
    char name[96]{};
    char brand[32]{};         // e.g. "Xiaomi", "Porsche", "Ferrari" (cars)
    char donor[64]{};         // e.g. "2018_porsche_911_gt3_rs" or "hatch-indy"
    char donorFolder[64]{};   // e.g. "Brands_Hatch" (tracks)
    int donorTrackId{-1};     // e.g. 22 (tracks)
    int lengthMeters{0};      // track length in meters
    char rootPath[256]{};     // "sdmc:/switch/rr3-native-rehost/mods/{cars|tracks}/<id>"

    // Optional per-car authentic AC physics parameters parsed from mod.json ("physics" block).
    bool hasPhysics{false};
    float massKg{0.0f};
    float bhp{0.0f};
    float torqueNm{0.0f};
    float brakeTorqueNm{0.0f};
    float topSpeedKmh{0.0f};
    float powerScale{1.0f};   // relative to donor Silvia S15 (1.0 = stock)
    float brakeScale{1.0f};   // relative to donor Silvia S15 (1.0 = stock)
    char drivetrain[16]{};    // "FWD", "RWD", "AWD"
    int gears{0};             // Real AC forward gear count (1=1-speed EV, 2=2-speed EV Taycan, 3..9=multi-gear; 0=donor default)
    bool isEv{false};         // True for electric vehicles (1-speed or 2-speed EV)
    int maxRpm{0};            // AC engine/motor limiter RPM
    float gearFracs[9]{};     // Normalized gear top-speed fractions in (0..1] ending at 1.0
    int gearFracCount{0};     // Valid count in gearFracs[]
    float chassisWidthM{0.0f};   // Exterior chassis width in meters ("dimensions_m"[0])
    float chassisHeightM{0.0f};  // Exterior chassis height in meters ("dimensions_m"[1])
    float chassisLengthM{0.0f};  // Exterior chassis length in meters ("dimensions_m"[2])

    // v0.88.0: Dynamic road surface & rally class metadata from mod.json
    char surface[16]{};          // Track: "tarmac"|"gravel"|"dirt"|"snow"|"concrete"|"mixed"
    bool isRally{false};         // Track or Car: rally stage / rally car flag
    int gravelPct{0};            // Track: 0..100 estimated loose-surface percentage
    char rallyClass[24]{};       // Car: "wrc"|"group_b"|"dakar"|"rally_street"|"none"
};

// Scans sdmc:/switch/rr3-native-rehost/mods/{cars,tracks}/*/mod.json
// and applies active_car_mod / active_track_mod from SwitchSettings.
void modManagerInit();
void modManagerRescan();

int modManagerCarCount();
const InstalledModInfo* modManagerCarAt(int index);
int modManagerActiveCarIndex();  // -1 = Stock (no car mod)
const InstalledModInfo* modManagerActiveCar();
bool modManagerSetActiveCarIndex(int index, bool persistToConfig);

int modManagerTrackCount();
const InstalledModInfo* modManagerTrackAt(int index);
int modManagerActiveTrackIndex();  // -1 = Stock (no track mod)
const InstalledModInfo* modManagerActiveTrack();
bool modManagerSetActiveTrackIndex(int index, bool persistToConfig);

// Scoped AC track VFS overlay gate: RR3 natively uses Tracks/Brands_Hatch/ as
// BOTH the MainMenu/Garage/Showroom 3D stage AND the Pre-Race Intro background
// on EVERY normal Career race. Keep track overrides disarmed by default so
// Garage car previews and normal Career pre-race intros always render stock
// Brands Hatch, and arm ONLY while launching/running an explicit Custom Race
// or Time Trial on an AC track mod.
void modManagerSetTrackOverlayArmed(bool armed);
bool modManagerTrackOverlayArmed();
void modManagerSetTrackOverlayLaunching(bool launching);
void modManagerSetGuestGlobal(uintptr_t guestGlobalAddr);

// Fast lock-guarded VFS overlay lookup called from writeContentPath() in
// guest_filesystem.cpp. Must stay small and never allocate on the hot path.
bool modManagerTryResolveOverlay(const char* relative, char* output,
                                 size_t outputSize);

// Resolves an auxiliary mod file (e.g. "dash_hud.json", "preview.png") using
// the exact hotfix priority order: SD hotfix -> SD root -> AOC hotfix ->
// RomFS hotfix -> base rootPath.
bool modManagerResolveCarAuxFile(const InstalledModInfo* car, const char* relFile,
                                 char* output, size_t outputSize);
bool modManagerResolveTrackAuxFile(const InstalledModInfo* track, const char* relFile,
                                   char* output, size_t outputSize);

}  // namespace rr3
