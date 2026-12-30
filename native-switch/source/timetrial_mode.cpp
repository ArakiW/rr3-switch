#include "rr3/timetrial_mode.hpp"

#include "rr3/cas_sharpen.hpp"
#include "rr3/elf_preflight.hpp"
#include "rr3/gfx_backend.hpp"
#include "rr3/guest_spline.hpp"
#include "rr3/guest_view_trace.hpp"
#include "rr3/mod_i18n_catalog.hpp"
#include "rr3/mod_manager.hpp"
#include "rr3/next_shaders.hpp"
#include "rr3/race_state_probe.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/stock_track_layouts.hpp"
#include "rr3/switch_platform.hpp"
#include "rr3/tls_probe.hpp"
#include "rr3/ui_control_probe.hpp"

#include <GLES2/gl2.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <vector>

extern "C" void* guestCodeWritableAddress(uintptr_t guestAddress);

namespace rr3 {
namespace {

constexpr const char* kTimeTrialLogPath =
    "sdmc:/switch/rr3-native-rehost.guest-view.log";
constexpr const char* kTimeTrialRecordsPath =
    "sdmc:/switch/rr3-native-rehost/save/timetrial_records.json";
constexpr const char* kTimeTrialAutoConfigPath =
    "sdmc:/switch/rr3-native-rehost/rr3-timetrial.txt";

// Verified libRealRacing3.so (AArch64) ELF virtual addresses from DebugRaceSelector 0x9f60ac
// & QuickRaceLauncher 0xa40730:
constexpr uintptr_t kTrackManagerGotVa = 0x1F6D648ULL;
constexpr uintptr_t kTweakablesGotVa = 0x1F6D670ULL;
constexpr uintptr_t kCarDatabaseGotVa = 0x1F6D678ULL;
constexpr uintptr_t kTrackMgrSetCurrentTrackVa = 0x1422D00ULL;
constexpr uintptr_t kProtectedIntGetVa = 0x991C8CULL;
constexpr uintptr_t kCarDbGetDescByIdVa = 0xC5C514ULL;
constexpr uintptr_t kRacerMgrClearVa = 0x134F2F0ULL;
constexpr uintptr_t kRacerMgrSetupGridVa = 0x135B7D4ULL;
constexpr uintptr_t kRacerMgrPopulateOpponentsVa = 0x13593CCULL;
constexpr uintptr_t kGlobalGetTierObjVa = 0x152DE3CULL;
constexpr uintptr_t kTierObjGetClassIdVa = 0x1372F90ULL;
constexpr uintptr_t kCarMarketGetCurrentCarVa = 0x1547E68ULL;
constexpr uintptr_t kGetCarDescVa = 0xCA430CULL;
constexpr uintptr_t kCarCustomInitDefaultVa = 0xC9C4FCULL;
constexpr uintptr_t kStdStringAssignVa = 0x1C67638ULL;
constexpr uintptr_t kCopyCarVecVa = 0x9F785CULL;
constexpr uintptr_t kCreateLoadingScreenVa = 0xB0DB58ULL;
constexpr uintptr_t kPopupManagerGetVa = 0x150A7E8ULL;
constexpr uintptr_t kPopupManagerDismissAllVa = 0x150AC30ULL;
constexpr uintptr_t kPopupManagerDismissActiveVa = 0x150ACACULL;
constexpr uintptr_t kScreenHideVa = 0x10BD9D4ULL;
constexpr uintptr_t kSwitchSceneVa = 0x13B6000ULL;

// Verified Tweakables array entry stride (0x78) & Drafting / Slipstreaming IDs:
constexpr uintptr_t kTweakableEntryStride = 0x78ULL;
constexpr uintptr_t kTweakableValOff = 0x40ULL;
constexpr uintptr_t kTweakableValPtrOff = 0x48ULL;
constexpr int kTweakIdSlipstreaming = 234;
constexpr int kTweakIdSlipstreamingAllModes = 235;
constexpr int kTweakIdNascarSlipstream = 650;
constexpr int kTweakIdNascarBlueHud = 664;

// Verified RuleSet_StandardGrid & RuleSet_MachineLearningGrid vtable slots (PT_LOAD[1] RW):
constexpr uintptr_t kStdGridVtApplySlotVa = 0x1EA6DA0ULL;
constexpr uintptr_t kStdGridVtPlaceSlotVa = 0x1EA6DA8ULL;
constexpr uintptr_t kMlGridVtApplySlotVa = 0x1E48418ULL;
constexpr uintptr_t kMlGridVtPlaceSlotVa = 0x1E48420ULL;
constexpr uintptr_t kStdGridApplyOrigVa = 0x101F1D8ULL;
constexpr uintptr_t kStdGridPlaceOrigVa = 0x101F25CULL;

// Verified CGlobal offsets:
constexpr uintptr_t kGlobalSceneStateOff = 448ULL;      // 1=InRace, 2=Loading, 3=MainMenu
constexpr uintptr_t kGlobalTierParentOff = 0x0478ULL;
constexpr uintptr_t kGlobalCarMarketOff = 0x0A50ULL;
constexpr uintptr_t kGlobalLoadingScreenOff = 0x10B80ULL;
constexpr uintptr_t kGlobalSelectedCarDescOff = 0x10BB0ULL;
constexpr uintptr_t kGlobalSelectedCarCfgOff = 0x10BB8ULL;
constexpr uintptr_t kGlobalSelectedCarVecOff = 0x10C28ULL;
constexpr uintptr_t kGlobalGameModeOff = 0x10C78ULL;    // GameMode enum (jump table 0x4b7e86)
constexpr uintptr_t kGlobalLapsOff = 0x10C80ULL;
constexpr uintptr_t kGlobalNumOpponentsOff = 0x10C84ULL;
constexpr uintptr_t kGlobalQuickLaunchFlagOff = 0x10CC0ULL;
constexpr uintptr_t kGlobalKilometerUnitsOff = 0x10CE1ULL;     // PlayerProfile + 61 (bKilometerUnits: 1=km/h, 0=mph, ELF 0xf5cb04)
constexpr uintptr_t kGlobalPreGridZeroOff = 0x113A0ULL;
constexpr uintptr_t kGlobalPlayerGridPosOff = 0x113B8ULL;
constexpr uintptr_t kGlobalRacerManagerOff = 0x12D50ULL;

// Verified RR3 GameMode enum values (jump table 0x4b7e86):
constexpr int32_t kGameModeElimination = 0;
constexpr int32_t kGameModeHeadToHead = 1;
constexpr int32_t kGameModeCup = 2;
constexpr int32_t kGameModeEndurance = 3;
constexpr int32_t kGameModeSpeedRecord = 6;
constexpr int32_t kGameModeAutocross = 8;
constexpr int32_t kGameModeSpeedSnap = 9;
constexpr int32_t kGameModeSandbox = 16;
constexpr int32_t kGameModeHunter = 17;
constexpr int32_t kGameModeTimeTrial = 18;

// Verified CarPhysicsBody velocity offsets (0x0c289b0..0x0c289e8: 117 units == 1.0 mph):
constexpr uintptr_t kCarPhysicsBodyPtrOff = 0x288ULL;
constexpr uintptr_t kPhysFwdVelOff = 0x154ULL;
constexpr uintptr_t kPhysLatVelOff = 0x15CULL;
constexpr float kPhysUnitsPerMph = 117.0f;
constexpr float kMphToKph = 1.609344f;

// Curated fallback track catalog (used until TrackManager enumerates live entries)
struct DefaultTrackName {
    int id;
    const char* name;
};
constexpr DefaultTrackName kCuratedTracks[] = {
    {22, "Brands Hatch - Indy"},
    {20, "Brands Hatch - GP"},
    {1, "Melbourne"},
    {4, "Silverstone - GP"},
    {6, "Silverstone - National"},
    {8, "Hockenheimring - GP"},
    {10, "Hockenheimring - Short"},
    {12, "Suzuka - GP"},
    {14, "Suzuka - East"},
    {16, "Spa-Francorchamps"},
    {18, "Mount Panorama (Bathurst)"},
    {25, "Indianapolis - Road Course"},
    {26, "Indianapolis - Speedway"},
    {28, "Laguna Seca"},
    {30, "Circuit des 24 Heures"},
    {33, "Monza - Road Course"},
    {34, "Monza - Junior"},
    {38, "Nurburgring - GP"},
    {40, "Dubai Autodrome - GP"},
    {44, "Circuit de Catalunya - GP"},
    {48, "Red Bull Ring - GP"},
    {52, "Daytona - Road Course"},
    {53, "Daytona - Speedway"},
    {56, "Porsche Test Track - Dynamic"},
};

Mutex g_ttMutex = 0;

TimeTrialTrackEntry g_tracks[kMaxTimeTrialTracks]{};
int g_trackCount = 0;
bool g_tracksEnumeratedLive = false;

TimeTrialLiveState g_live{};

// Pending commands queued from menu/UI thread and serviced on guest input thread
std::atomic<bool> g_pendingLaunch{false};
std::atomic<bool> g_pendingReturnMenu{false};
std::atomic<int> g_pendingTrackId{22};
std::atomic<int> g_pendingRaceMode{0};        // 0..10 (all safe custom race modes)
std::atomic<int> g_pendingLaps{3};
std::atomic<int> g_pendingOpponents{0};
std::atomic<int> g_pendingGridPos{1};         // 1..22 (0 = last)
std::atomic<bool> g_pendingAutoModCar{true};
std::atomic<bool> g_pendingDrafting{false};
std::atomic<int> g_pendingOppPreset{0};       // 0=Auto, 1=OneMake, 2=GT3, 3=Hyper, 4=CustomIDs
char g_pendingOppIds[128] = "609,155,156,6,2";
std::atomic<uintptr_t> g_pendingLockedCarDesc{0};   // Non-zero on Instant Restart to lock exact active car
std::atomic<bool> g_pendingForceStockTrack{false};  // True when restarting a stock track / Career race
std::atomic<int> g_pendingRawGameMode{-1};          // >=0 preserves exact Career GameMode on Instant Restart

struct LastRaceLaunchSnapshot {
    bool valid{false};
    int trackId{22};
    int raceMode{0};
    int laps{3};
    int numOpponents{0};
    int startingGridPos{1};
    bool draftingEnabled{false};
    int opponentPreset{0};
    char opponentIds[128]{"609,155,156,6,2"};
    uintptr_t carDescPtr{0};
    bool useTrackModOverlay{false};
};
LastRaceLaunchSnapshot g_lastLaunch{};

// Safe in-race -> MainMenu -> relaunch handoff state (guest input thread only)
bool g_relaunchAfterMenu{false};
unsigned long long g_relaunchMenuReadyFrame{0};

// Auto-launch config from rr3-timetrial.txt (for automated Eden verification)
bool g_autoCfgChecked = false;
bool g_autoCfgPresent = false;
bool g_autoLaunchArmed = false;
unsigned long long g_autoLaunchFrame = 0;
unsigned long long g_autoRestartFrame = 0;
int g_autoLaunchTrackId = 22;
int g_autoLaunchRaceMode = 0;
int g_autoLaunchLaps = 3;
int g_autoLaunchOpponents = 0;
int g_autoLaunchGridPos = 8;
bool g_autoLaunchDrafting = false;
int g_autoLaunchOppPreset = 0;
char g_autoLaunchOppIds[128] = "609,155,156,6,2";

// Snapshot of stock Drafting Tweakables so Career / MainMenu stays 100% pristine
bool g_draftTweakSaved = false;
bool g_draftTweakActive = false;
uint8_t g_draftOrig234 = 1;
uint8_t g_draftOrig235 = 0;
uint8_t g_draftOrig650 = 1;
uint8_t g_draftOrig664 = 0;

// Lock-free Starting Grid Position override for RuleSet_StandardGrid vtable hook
// (Invoked directly on guest thread with guest TPIDR_EL0 — ZERO host TLS/libc calls!)
using GridApplyFn = void (*)(void*, void*);
using GridPlaceFn = void (*)(void*, int);
GridApplyFn g_origStandardGridApply = nullptr;
GridPlaceFn g_origStandardGridPlace = nullptr;
bool g_customGridHookInstalled = false;
std::atomic<int> g_customGridPosOverride{0};  // 0=passthrough (Career/TT), 1..22=Custom P1..P22
std::atomic<int> g_gridApplyHits{0};
std::atomic<int> g_gridPlaceHits{0};
std::atomic<int> g_gridLastAppliedSlot{0};
std::atomic<int> g_gridLastPlacedSlot{0};
std::atomic<int> g_gridLastTotalCars{0};
bool g_gridHookLogged = false;

// Lock-free NFS 2015 ("极品飞车19") Dynamic Drift Chase Camera hook on RaceCamera::BuildMatrix (0x1341974).
// Invoked directly on the guest render/sim thread with guest TPIDR_EL0:
// ZERO host TLS, ZERO mutex, ZERO libc/libm calls — pure register FP math + atomic int loads!
using RaceCamBuildMatrixFn = void (*)(void*);
RaceCamBuildMatrixFn g_origRaceCameraBuildMatrix = nullptr;
bool g_chaseCamHookInstalled = false;
std::atomic<int> g_chaseCamStyleAtomic{0};     // 0=Stock, 1=Nfs19Dynamic, 2=Nfs19LowWide
std::atomic<int> g_camDistPctAtomic{100};      // 65..140
std::atomic<int> g_camHeightPctAtomic{100};    // 65..140
std::atomic<int> g_camFovOffAtomic{0};         // -12..18 deg
std::atomic<int> g_camSwingPctAtomic{100};     // 0..150
std::atomic<int> g_camRollPctAtomic{100};      // 0..150
std::atomic<int> g_cockpitSeatForeCmAtomic{0};   // -8..14 cm (cantrail-safe)
std::atomic<int> g_cockpitSeatHeightCmAtomic{0}; // -10..4 cm (roof-safe)
std::atomic<int> g_cockpitFovOffAtomic{0};       // -15..20 deg (Cockpit / Bonnet / Bumper)
std::atomic<int> g_cockpitLookApexPctAtomic{0};  // 0..150% (Look-to-Apex yaw + Head Sway roll)
std::atomic<int> g_cockpitLowRoofAtomic{0};      // 1 when active car exterior height < 1.38m (supercar roof clearance)
std::atomic<int> g_liveSurfaceTypeAtomic{0};     // 0=Tarmac, 1=Gravel, 2=Dirt, 3=Grass, 4=Concrete, 5=Snow
std::atomic<int> g_liveLooseFracMilli{0};        // [0..1000] loose/kerb wheel fraction
std::atomic<int> g_liveOnKerbAtomic{0};          // 0/1 live FMC kerb contact
std::atomic<uint32_t> g_liveFmcMaskAtomic{0};    // Raw CarPhysicsBody + 0xEB4 bitmask
std::atomic<int> g_liveWheelGravelCnt{0};        // 0..4 wheels on FMC gravel
std::atomic<int> g_liveWheelDirtCnt{0};          // 0..4 wheels on FMC dirt
std::atomic<int> g_liveWheelGrassCnt{0};         // 0..4 wheels on FMC grass
std::atomic<int> g_liveWheelKerbCnt{0};          // 0..4 wheels on FMC kerb
std::atomic<int> g_liveWheelRoadCnt{0};          // 0..4 wheels on FMC road
std::atomic<int> g_camExtraDistMilliU{0};      // Oversized truck/SUV/bus chase back-off (RR3 units * 1000)
std::atomic<int> g_camExtraHeightMilliU{0};    // Oversized truck/SUV/bus chase lift (RR3 units * 1000)
std::atomic<int> g_camSteerMilli{0};           // [-1000, +1000]
std::atomic<int> g_camThrottleMilli{0};        // [0, 1000]
std::atomic<int> g_camBrakeMilli{0};           // [0, 1000]
std::atomic<int> g_camDecelMilli{0};           // [0, 1000] physical deceleration brake signal
std::atomic<int> g_camSpeedMphMilli{0};        // speedMph * 1000
std::atomic<int> g_camSlipMilliRad{0};         // slipRad * 1000
std::atomic<int> g_chaseCamHits{0};
std::atomic<int> g_chaseCamActiveHits{0};
std::atomic<int> g_chaseCamAdoptedCount{0};
std::atomic<uint64_t> g_camProbePtr{0};
std::atomic<int> g_camProbeDistMilli{0};
std::atomic<int> g_camProbeHeightMilli{0};
std::atomic<int> g_camProbeFovMilli{0};
std::atomic<int> g_camProbeBrakePullMilli{0};
std::atomic<int> g_camProbeDriftMilli{0};
std::atomic<int> g_camProbeOrbLagMilliDeg{0};
std::atomic<int> g_camProbeCarYMilli{0};
int g_lastLoggedAdoptedCount = 0;
float g_prevPhysSpeedMph = 0.0f;
uint64_t g_prevPhysSpeedTick = 0;
std::atomic<uint64_t> g_raceCamBuildCalls{0};
std::atomic<int> g_activeRaceCamView{-1};      // 0=Chase, 1=Cockpit, 3=Bonnet, 4=Bumper, -1=unknown
std::atomic<uint32_t> g_raceSessionGen{1};     // Incremented on race exit to reset smoother cleanly
bool g_chaseCamHookLogged = false;

// Pure register FP trig helpers safe under guest TPIDR_EL0 (ZERO host TLS/libm calls).
inline float camFastSin(float x) {
    constexpr float kPi = 3.14159265f;
    constexpr float kTwoPi = 6.28318531f;
    constexpr float kHalfPi = 1.57079633f;
    while (x > kPi) x -= kTwoPi;
    while (x < -kPi) x += kTwoPi;
    if (x > kHalfPi) x = kPi - x;
    else if (x < -kHalfPi) x = -kPi - x;
    const float x2 = x * x;
    return x * (1.0f - x2 * (0.16666667f - x2 * (0.00833333f - x2 * 0.00019841f)));
}

inline float camFastCos(float x) {
    return camFastSin(x + 1.57079633f);
}

inline float camFastAtan2(float y, float x) {
    constexpr float kPi = 3.14159265f;
    constexpr float kHalfPi = 1.57079633f;
    if (x == 0.0f && y == 0.0f) return 0.0f;
    const float ax = x < 0.0f ? -x : x;
    const float ay = y < 0.0f ? -y : y;
    float res = 0.0f;
    if (ax >= ay) {
        const float z = y / x;
        res = z / (1.0f + 0.28125f * z * z);
        if (x < 0.0f) {
            res += (y >= 0.0f) ? kPi : -kPi;
        }
    } else {
        const float z = x / y;
        const float a = z / (1.0f + 0.28125f * z * z);
        res = (y >= 0.0f ? kHalfPi : -kHalfPi) - a;
    }
    return res;
}

// Single-threaded guest-side smoother state (touched ONLY inside hookedRaceCameraBuildMatrix)
struct NfsChaseCamSmoothState {
    void* lastCam{nullptr};
    void* candidateCam{nullptr};
    int candidateStreak{0};
    uint32_t sessionGen{0};
    int nonChaseStreak{0};
    uint64_t lastSmoothTick{0};
    bool hasInit{false};
    float camHeadingRad{0.0f};
    float effDistU{186.0f};
    float effHeightU{52.0f};
    float driftMag{0.0f};
    float brakePull{0.0f};
    float rollDeg{0.0f};
    float fovAddDeg{0.0f};
    float noseLeadU{22.0f};
};
NfsChaseCamSmoothState g_nfsCamSmooth{};

// Single-threaded guest-side smoother state for Cockpit Look-to-Apex / Head Sway
// (pure register FP math under guest TPIDR_EL0 — ZERO host TLS/libc/libm calls).
struct CockpitCamSmoothState {
    void* lastCam{nullptr};
    uint32_t sessionGen{0};
    uint64_t lastTick{0};
    bool hasInit{false};
    float lookYawRad{0.0f};
    float headRollRad{0.0f};
};
CockpitCamSmoothState g_cockpitCamSmooth{};

[[gnu::noinline]] void applyCockpitFirstPersonCamera(void* cam, int32_t view) {
    auto* base = static_cast<uint8_t*>(cam);
    const int seatForeCm = (view == 1) ? g_cockpitSeatForeCmAtomic.load(std::memory_order_relaxed) : 0;
    const int seatHeightCm = (view == 1) ? g_cockpitSeatHeightCmAtomic.load(std::memory_order_relaxed) : 0;
    const int fpFovOff = g_cockpitFovOffAtomic.load(std::memory_order_relaxed);
    const int lookApexPct = (view == 1) ? g_cockpitLookApexPctAtomic.load(std::memory_order_relaxed) : 0;

    if (seatForeCm == 0 && seatHeightCm == 0 && fpFovOff == 0 && lookApexPct <= 0) {
        g_origRaceCameraBuildMatrix(cam);
        return;
    }

    auto* pFov = reinterpret_cast<float*>(base + 0x60C);
    const float origFov = *pFov;
    if (fpFovOff != 0) {
        float newFov = origFov + static_cast<float>(fpFovOff);
        if (newFov < 32.0f) newFov = 32.0f;
        if (newFov > 95.0f) newFov = 95.0f;
        *pFov = newFov;
    }

    g_origRaceCameraBuildMatrix(cam);
    *pFov = origFov;

    if (view != 1) {
        return;
    }

    // Verified ELF 0x1341cc4..0x1341ccc: cam + 0x428 holds the final 4x4 column-major
    // camera-to-world matrix M[16] (col0=Right, col1=Up, col2=Back [-col2=Forward],
    // col3=WorldEyePos in 32 RR3 units/meter).
    auto* m = reinterpret_cast<float*>(base + 0x428);
    int clampedFore = seatForeCm;
    if (clampedFore < -8) clampedFore = -8;
    if (clampedFore > 14) clampedFore = 14;
    if (clampedFore != 0) {
        const float foreU = static_cast<float>(clampedFore) * 0.32f;
        m[12] -= m[8] * foreU;
        m[13] -= m[9] * foreU;
        m[14] -= m[10] * foreU;
    }
    if (seatHeightCm != 0) {
        float effHeightCm = static_cast<float>(seatHeightCm);
        if (effHeightCm > 0.0f) {
            // Sloping coupe roofline & A-pillar cantrail near-clip protection (RR3 near=5.0u/15.6cm):
            // max +4.0 cm at fore>=0, smoothly capped down to +1.0 cm at max rearward fore=-8 cm!
            float maxUpCm = 4.0f;
            if (clampedFore < 0) {
                const float backFrac = static_cast<float>(-clampedFore) / 8.0f;
                maxUpCm = 4.0f - 3.0f * backFrac;
            }
            if (g_cockpitLowRoofAtomic.load(std::memory_order_relaxed) != 0) {
                maxUpCm *= 0.75f;
            }
            if (effHeightCm > maxUpCm) effHeightCm = maxUpCm;
        } else if (effHeightCm < -10.0f) {
            effHeightCm = -10.0f;
        }
        const float upU = effHeightCm * 0.32f;
        m[12] += m[4] * upU;
        m[13] += m[5] * upU;
        m[14] += m[6] * upU;
    }
    if (lookApexPct > 0) {
        const uint32_t curGen = g_raceSessionGen.load(std::memory_order_relaxed);
        const uint64_t nowTick = armGetSystemTick();
        if (!g_cockpitCamSmooth.hasInit || g_cockpitCamSmooth.sessionGen != curGen ||
            g_cockpitCamSmooth.lastCam != cam) {
            g_cockpitCamSmooth = CockpitCamSmoothState{};
            g_cockpitCamSmooth.lastCam = cam;
            g_cockpitCamSmooth.sessionGen = curGen;
            g_cockpitCamSmooth.lastTick = nowTick;
            g_cockpitCamSmooth.hasInit = true;
        } else if (nowTick > g_cockpitCamSmooth.lastTick) {
            const float rawDt =
                static_cast<float>(armTicksToNs(nowTick - g_cockpitCamSmooth.lastTick)) * 1e-9f;
            if (rawDt >= 0.004f) {
                g_cockpitCamSmooth.lastTick = nowTick;
                const float dtSec = (rawDt > 0.050f) ? 0.050f : rawDt;
                float alpha = 0.14f * (dtSec * 60.0f);
                if (alpha > 0.75f) alpha = 0.75f;
                const float speedMph =
                    static_cast<float>(g_camSpeedMphMilli.load(std::memory_order_relaxed)) * 0.001f;
                const float steer =
                    static_cast<float>(g_camSteerMilli.load(std::memory_order_relaxed)) * 0.001f;
                float slipRad =
                    static_cast<float>(g_camSlipMilliRad.load(std::memory_order_relaxed)) * 0.001f;
                if (slipRad < -0.55f) slipRad = -0.55f;
                if (slipRad > 0.55f) slipRad = 0.55f;
                float speedGate = (speedMph - 8.0f) / 18.0f;
                if (speedGate < 0.0f) speedGate = 0.0f;
                if (speedGate > 1.0f) speedGate = 1.0f;
                const float lookScale = static_cast<float>(lookApexPct) * 0.01f;
                const float cornerSig = (steer * 0.58f + slipRad * 0.72f) * speedGate;
                float targetYaw = -cornerSig * 0.1745f * lookScale;  // up to ~10 deg @ 100%
                if (targetYaw < -0.28f) targetYaw = -0.28f;
                if (targetYaw > 0.28f) targetYaw = 0.28f;
                float targetRoll = cornerSig * 0.056f * lookScale;   // up to ~3.2 deg @ 100%
                if (targetRoll < -0.10f) targetRoll = -0.10f;
                if (targetRoll > 0.10f) targetRoll = 0.10f;
                g_cockpitCamSmooth.lookYawRad += (targetYaw - g_cockpitCamSmooth.lookYawRad) * alpha;
                g_cockpitCamSmooth.headRollRad += (targetRoll - g_cockpitCamSmooth.headRollRad) * alpha;
            }
        }
        // Orthonormal post-rotation around local Y (Look-to-Apex yaw) then local Z (Head Sway roll)
        const float cy = camFastCos(g_cockpitCamSmooth.lookYawRad);
        const float sy = camFastSin(g_cockpitCamSmooth.lookYawRad);
        float r0 = m[0], r1 = m[1], r2 = m[2];
        float u0 = m[4], u1 = m[5], u2 = m[6];
        float b0 = m[8], b1 = m[9], b2 = m[10];
        const float nr0 = r0 * cy - b0 * sy;
        const float nr1 = r1 * cy - b1 * sy;
        const float nr2 = r2 * cy - b2 * sy;
        const float nb0 = r0 * sy + b0 * cy;
        const float nb1 = r1 * sy + b1 * cy;
        const float nb2 = r2 * sy + b2 * cy;
        const float cr = camFastCos(g_cockpitCamSmooth.headRollRad);
        const float sr = camFastSin(g_cockpitCamSmooth.headRollRad);
        m[0] = nr0 * cr + u0 * sr;
        m[1] = nr1 * cr + u1 * sr;
        m[2] = nr2 * cr + u2 * sr;
        m[4] = -nr0 * sr + u0 * cr;
        m[5] = -nr1 * sr + u1 * cr;
        m[6] = -nr2 * sr + u2 * cr;
        m[8] = nb0;
        m[9] = nb1;
        m[10] = nb2;
    }
}

[[gnu::noinline]] void hookedRaceCameraBuildMatrix(void* cam) {
    if (g_origRaceCameraBuildMatrix == nullptr) {
        return;
    }
    if (cam == nullptr) {
        g_origRaceCameraBuildMatrix(cam);
        return;
    }
    auto* base = static_cast<uint8_t*>(cam);
    int32_t view = *reinterpret_cast<const int32_t*>(base + 0x63C);
    if (view == -1) {
        view = *reinterpret_cast<const int32_t*>(base + 0x634);
    }
    // Always publish active camera view (even when style==0 Stock) so post-processing
    // weather effects can cleanly detect Cockpit view (view == 1) and mask the interior!
    // Reset to -1 outside [0..8] so Intro / Replay / Photo Mode never stay stuck on Cockpit!
    g_raceCamBuildCalls.fetch_add(1, std::memory_order_relaxed);
    if (view >= 0 && view <= 8) {
        g_activeRaceCamView.store(view, std::memory_order_relaxed);
    } else {
        g_activeRaceCamView.store(-1, std::memory_order_relaxed);
    }
    const int style = g_chaseCamStyleAtomic.load(std::memory_order_relaxed);
    const float extraDistU =
        static_cast<float>(g_camExtraDistMilliU.load(std::memory_order_relaxed)) * 0.001f;
    const float extraHeightU =
        static_cast<float>(g_camExtraHeightMilliU.load(std::memory_order_relaxed)) * 0.001f;
    if (style <= 0) {
        if (view == 1 || view == 3 || view == 4) {
            applyCockpitFirstPersonCamera(cam, view);
            return;
        }
        // Oversized vehicles (e.g. 6.6m/3.3m Dakar racing trucks, 13m buses, tall SUVs)
        // on compact sports-car donors place RR3's stock chase camera right inside/against
        // the rear tailgate. Push stock chase cleanly back & up and restore after BuildMatrix!
        if (view == 0 && (extraDistU > 24.0f || extraHeightU > 12.0f)) {
            auto* const stockCar = *reinterpret_cast<const uint8_t* const*>(base + 0x6A0);
            if (stockCar != nullptr) {
                auto* pX = reinterpret_cast<float*>(base + 0x3E8);
                auto* pY = reinterpret_cast<float*>(base + 0x3EC);
                auto* pZ = reinterpret_cast<float*>(base + 0x3F0);
                const float ox = *pX;
                const float oy = *pY;
                const float oz = *pZ;
                const float cx = static_cast<float>(*reinterpret_cast<const int32_t*>(stockCar + 0xC8)) * 0.125f;
                const float cz = static_cast<float>(*reinterpret_cast<const int32_t*>(stockCar + 0xCC)) * 0.125f;
                const float cy = static_cast<float>(*reinterpret_cast<const int32_t*>(stockCar + 0xD0)) * 0.125f;
                const float bx = ox - cx;
                const float bz = oz - cz;
                const float hDistSq = bx * bx + bz * bz;
                float ux = 0.0f;
                float uz = 1.0f;
                float hDist = 0.0f;
                if (hDistSq > 64.0f && hDistSq < 4000000.0f) {
                    hDist = std::sqrt(hDistSq);
                    ux = bx / hDist;
                    uz = bz / hDist;
                } else {
                    const int32_t cyaw = *reinterpret_cast<const int32_t*>(stockCar + 0x104);
                    const float yawRad = static_cast<float>(cyaw) * 3.7450703e-7f;
                    // carFwd = (-sin, -cos) => behind car = (+sin, +cos)
                    ux = camFastSin(yawRad);
                    uz = camFastCos(yawRad);
                }
                const float minClearDist = 152.0f + extraDistU;
                const float wantDist = (hDist + extraDistU > minClearDist) ? (hDist + extraDistU) : minClearDist;
                const float minClearY = cy + 56.0f + extraHeightU;
                const float wantY = (oy + extraHeightU > minClearY) ? (oy + extraHeightU) : minClearY;
                *pX = cx + ux * wantDist;
                *pY = wantY;
                *pZ = cz + uz * wantDist;
                g_origRaceCameraBuildMatrix(cam);
                *pX = ox;
                *pY = oy;
                *pZ = oz;
                return;
            }
        }
        g_origRaceCameraBuildMatrix(cam);
        return;
    }
    g_chaseCamHits.fetch_add(1, std::memory_order_relaxed);
    // Active STRICTLY on CAM_VIEW_BEHIND (0). Leave Garage/Photo untouched; apply Cockpit/1P tuning on 1/3/4!
    if (view != 0) {
        if (g_nfsCamSmooth.lastCam == cam) {
            if (++g_nfsCamSmooth.nonChaseStreak >= 8) {
                g_nfsCamSmooth = NfsChaseCamSmoothState{};
            }
        }
        if (view == 1 || view == 3 || view == 4) {
            applyCockpitFirstPersonCamera(cam, view);
            return;
        }
        g_origRaceCameraBuildMatrix(cam);
        return;
    }

    auto* const car = *reinterpret_cast<const uint8_t* const*>(base + 0x6A0);
    if (car == nullptr) {
        g_origRaceCameraBuildMatrix(cam);
        return;
    }

    // Save stock camera fields so RR3's spring integrator (0x1345388) stays 100% stable!
    auto* pCamX = reinterpret_cast<float*>(base + 0x3E8);
    auto* pCamY = reinterpret_cast<float*>(base + 0x3EC);
    auto* pCamZ = reinterpret_cast<float*>(base + 0x3F0);
    auto* pYaw = reinterpret_cast<int32_t*>(base + 0x40C);
    auto* pPitch = reinterpret_cast<int32_t*>(base + 0x614);
    auto* pRoll = reinterpret_cast<int32_t*>(base + 0x618);
    auto* pFov = reinterpret_cast<float*>(base + 0x60C);

    const float origX = *pCamX;
    const float origY = *pCamY;
    const float origZ = *pCamZ;
    const int32_t origYaw = *pYaw;
    const int32_t origPitch = *pPitch;
    const int32_t origRoll = *pRoll;
    const float origFov = *pFov;

    // Car world position in RR3's 32-unit/m camera space (0x1345c88: [c8]=X, [d0]=Y_up, [cc]=Z)
    // and exact car body yaw fixed-point angle at [car + 0x104] (verified at 0x1345be4 & 0xb02748:
    //   forward(yaw) = (-sin(yaw), 0, -cos(yaw)), +yaw rotates LEFT / CCW from above).
    const float carX = static_cast<float>(*reinterpret_cast<const int32_t*>(car + 0xC8)) * 0.125f;
    const float carZ = static_cast<float>(*reinterpret_cast<const int32_t*>(car + 0xCC)) * 0.125f;
    const float carY = static_cast<float>(*reinterpret_cast<const int32_t*>(car + 0xD0)) * 0.125f;
    const int32_t carYaw = *reinterpret_cast<const int32_t*>(car + 0x104);

    const float dx = carX - origX;
    const float dz = carZ - origZ;
    const float distSq = dx * dx + dz * dz;
    if (g_nfsCamSmooth.hasInit || (distSq > 4.0f && distSq < 4000000.0f)) {
        const float speedMph = static_cast<float>(g_camSpeedMphMilli.load(std::memory_order_relaxed)) * 0.001f;
        const float slipRad = static_cast<float>(g_camSlipMilliRad.load(std::memory_order_relaxed)) * 0.001f;
        const float steer = static_cast<float>(g_camSteerMilli.load(std::memory_order_relaxed)) * 0.001f;
        const float throttle = static_cast<float>(g_camThrottleMilli.load(std::memory_order_relaxed)) * 0.001f;
        const float brakeIn = static_cast<float>(g_camBrakeMilli.load(std::memory_order_relaxed)) * 0.001f;
        const float decelSig = static_cast<float>(g_camDecelMilli.load(std::memory_order_relaxed)) * 0.001f;
        const float brake = (brakeIn > decelSig) ? brakeIn : decelSig;

        const uint32_t curSessionGen = g_raceSessionGen.load(std::memory_order_relaxed);
        if (g_nfsCamSmooth.sessionGen != curSessionGen) {
            g_nfsCamSmooth = NfsChaseCamSmoothState{};
            g_nfsCamSmooth.sessionGen = curSessionGen;
        }
        if (g_nfsCamSmooth.lastCam == nullptr) {
            g_nfsCamSmooth.lastCam = cam;
            g_nfsCamSmooth.candidateCam = nullptr;
            g_nfsCamSmooth.candidateStreak = 0;
            g_nfsCamSmooth.nonChaseStreak = 0;
        } else if (g_nfsCamSmooth.lastCam != cam) {
            // Career Mode Retry allocates a fresh RaceCamera* while sceneState stays 1 and view stays 0.
            // Mirror/PIP secondary cameras alternate 1:1 with lastCam (streak resets to 0 on main pass),
            // whereas a newly spawned main RaceCamera repeats consecutively -> adopt after >= 2 calls!
            if (g_nfsCamSmooth.candidateCam == cam) {
                ++g_nfsCamSmooth.candidateStreak;
            } else {
                g_nfsCamSmooth.candidateCam = cam;
                g_nfsCamSmooth.candidateStreak = 1;
            }
            if (g_nfsCamSmooth.candidateStreak >= 2 || g_nfsCamSmooth.nonChaseStreak >= 8) {
                g_nfsCamSmooth = NfsChaseCamSmoothState{};
                g_nfsCamSmooth.sessionGen = curSessionGen;
                g_nfsCamSmooth.lastCam = cam;
                g_chaseCamAdoptedCount.fetch_add(1, std::memory_order_relaxed);
            } else {
                g_origRaceCameraBuildMatrix(cam);
                return;
            }
        } else {
            g_nfsCamSmooth.candidateCam = nullptr;
            g_nfsCamSmooth.candidateStreak = 0;
            g_nfsCamSmooth.nonChaseStreak = 0;
        }

        // Fixed-point angle constants (1 full circle = 2^24 = 16777216 units)
        constexpr float kAnglePerDeg = 46603.3778f;
        constexpr float kAnglePerRad = 2670176.86f;
        constexpr float kRadPerAngle = 3.7450703e-7f;
        constexpr float kPi = 3.14159265f;
        constexpr float kTwoPi = 6.28318531f;

        auto wrapPi = [](float a) -> float {
            while (a > kPi) a -= kTwoPi;
            while (a < -kPi) a += kTwoPi;
            return a;
        };

        // Exact absolute car heading in radians (verified against 0xb02748 RotateY):
        //   carFwd = (-sin(carYawRad), 0, -cos(carYawRad))
        const float carYawRad = wrapPi(static_cast<float>(carYaw) * kRadPerAngle);
        const float carFwdX = -camFastSin(carYawRad);
        const float carFwdZ = -camFastCos(carYawRad);

        const bool lowWide = (style == 2);
        const float distScale =
            static_cast<float>(g_camDistPctAtomic.load(std::memory_order_relaxed)) * 0.01f;
        const float heightScale =
            static_cast<float>(g_camHeightPctAtomic.load(std::memory_order_relaxed)) * 0.01f;
        const float fovOffset =
            static_cast<float>(g_camFovOffAtomic.load(std::memory_order_relaxed));
        const float swingScale =
            static_cast<float>(g_camSwingPctAtomic.load(std::memory_order_relaxed)) * 0.01f;
        const float rollScale =
            static_cast<float>(g_camRollPctAtomic.load(std::memory_order_relaxed)) * 0.01f;

        // Authentic Need for Speed 2015 ("极品飞车19") low rear-bumper action framing:
        // closer & lower stance scaled smoothly by the user's live menu sliders +
        // automatic chassis-dimension back-off for oversized trucks/buses/SUVs!
        const float baseDistU = ((lowWide ? 148.0f : 164.0f) + extraDistU) * distScale;
        const float baseHeightU = ((lowWide ? 36.0f : 44.0f) + extraHeightU) * heightScale;

        // Frame-rate independent smoothing + multi-pass deduplication:
        // If BuildMatrix is invoked twice within <4ms (same render frame), reuse the
        // already-integrated camera state instead of double-stepping the spring!
        const uint64_t camNowTick = armGetSystemTick();
        float camDtSec = 1.0f / 60.0f;
        bool stepSmoothing = true;
        if (g_nfsCamSmooth.hasInit && g_nfsCamSmooth.lastSmoothTick != 0 &&
            camNowTick > g_nfsCamSmooth.lastSmoothTick) {
            const float rawDt =
                static_cast<float>(armTicksToNs(camNowTick - g_nfsCamSmooth.lastSmoothTick)) * 1e-9f;
            if (rawDt < 0.004f) {
                stepSmoothing = false;
            } else {
                camDtSec = (rawDt > 0.050f) ? 0.050f : rawDt;
            }
        }
        auto dtAlpha = [&](float a60) -> float {
            if (a60 <= 0.0f) return 0.0f;
            if (a60 >= 1.0f) return 1.0f;
            return 1.0f - std::pow(1.0f - a60, camDtSec * 60.0f);
        };

        if (!g_nfsCamSmooth.hasInit) {
            g_nfsCamSmooth.camHeadingRad = carYawRad;
            g_nfsCamSmooth.effDistU = baseDistU;
            g_nfsCamSmooth.effHeightU = baseHeightU;
            g_nfsCamSmooth.noseLeadU = 26.0f;
            g_nfsCamSmooth.brakePull = 0.0f;
            g_nfsCamSmooth.lastSmoothTick = camNowTick;
            g_nfsCamSmooth.hasInit = true;
            stepSmoothing = false;
        }

        // Speed & drift signals (strictly speed-gated so stopped maneuvers stay centered!)
        float spdNorm = speedMph / 165.0f;
        if (spdNorm < 0.0f) spdNorm = 0.0f;
        if (spdNorm > 1.15f) spdNorm = 1.15f;
        float speedGate = (speedMph - 7.0f) / 20.0f;
        if (speedGate < 0.0f) speedGate = 0.0f;
        if (speedGate > 1.0f) speedGate = 1.0f;
        float brakeGate = (speedMph - 4.0f) / 14.0f;
        if (brakeGate < 0.0f) brakeGate = 0.0f;
        if (brakeGate > 1.0f) brakeGate = 1.0f;

        float orbLagRad = wrapPi(carYawRad - g_nfsCamSmooth.camHeadingRad);
        if (stepSmoothing) {
            g_nfsCamSmooth.lastSmoothTick = camNowTick;

            const float targetBrakePull = brake * brakeGate;
            const float brakeAlpha60 = (targetBrakePull > g_nfsCamSmooth.brakePull) ? 0.28f : 0.09f;
            g_nfsCamSmooth.brakePull += (targetBrakePull - g_nfsCamSmooth.brakePull) * dtAlpha(brakeAlpha60);

            // Adjustable NFS 19 outside rear-quarter drift orbit:
            //   swingScale=0% -> rigid tail lock (trackAlpha=0.45)
            //   swingScale=100% -> authentic NFS 2015 drift lag (trackAlpha=0.19 -> 0.07 at speed)
            const float steerSwing = -(steer * speedGate) * (lowWide ? 0.24f : 0.17f) * swingScale;
            const float targetHeadingRad = wrapPi(carYawRad + steerSwing);
            const float headingErr = wrapPi(targetHeadingRad - g_nfsCamSmooth.camHeadingRad);
            const float swingBlend = swingScale > 1.0f ? 1.0f : (swingScale < 0.0f ? 0.0f : swingScale);
            const float looseAlpha = 0.19f - 0.12f * speedGate;
            const float trackAlpha60 = 0.45f * (1.0f - swingBlend) + looseAlpha * swingBlend;
            g_nfsCamSmooth.camHeadingRad = wrapPi(g_nfsCamSmooth.camHeadingRad + headingErr * dtAlpha(trackAlpha60));

            // Enforce outside-quarter orbit cone scaled by swingScale
            orbLagRad = wrapPi(carYawRad - g_nfsCamSmooth.camHeadingRad);
            float swingConeScale = swingScale;
            if (swingConeScale < 0.05f) swingConeScale = 0.05f;
            if (swingConeScale > 1.50f) swingConeScale = 1.50f;
            const float maxOrbitLagRad = (lowWide ? 0.68f : 0.58f) * swingConeScale;
            if (orbLagRad > maxOrbitLagRad) {
                g_nfsCamSmooth.camHeadingRad = wrapPi(carYawRad - maxOrbitLagRad);
                orbLagRad = maxOrbitLagRad;
            } else if (orbLagRad < -maxOrbitLagRad) {
                g_nfsCamSmooth.camHeadingRad = wrapPi(carYawRad + maxOrbitLagRad);
                orbLagRad = -maxOrbitLagRad;
            }

            // Effective drift magnitude from both physical CarPhysicsBody slip and real heading lag
            const float absSlip = slipRad < 0.0f ? -slipRad : slipRad;
            const float absLag = orbLagRad < 0.0f ? -orbLagRad : orbLagRad;
            float rawDriftRad = absSlip > absLag ? absSlip : absLag;
            if (rawDriftRad > 1.10f) rawDriftRad = 1.10f;
            float targetDriftMag = (rawDriftRad / 0.36f) * speedGate;
            if (targetDriftMag > 1.35f) targetDriftMag = 1.35f;

            // Authentic NFS 2015 distance dynamics with safe rear-bumper floor
            // (dynamically expanded for oversized trucks/SUVs/buses so rear tailgate never clips!):
            float targetDistU =
                baseDistU
                + 22.0f * (spdNorm * 0.65f + throttle * spdNorm * 0.35f)
                - g_nfsCamSmooth.brakePull * (lowWide ? 34.0f : 28.0f) * distScale
                - targetDriftMag * (lowWide ? 34.0f : 28.0f) * (0.45f + 0.55f * rollScale) * distScale;
            const float minDistFloor = 112.0f + extraDistU;
            float minDistU = minDistFloor * distScale;
            if (minDistU < minDistFloor) minDistU = minDistFloor;
            const float maxDistU = (228.0f + extraDistU * 1.15f) * distScale;
            if (targetDistU < minDistU) targetDistU = minDistU;
            if (targetDistU > maxDistU) targetDistU = maxDistU;

            const float targetHeightU = baseHeightU
                                        - targetDriftMag * (lowWide ? 6.5f : 5.0f) * heightScale
                                        - g_nfsCamSmooth.brakePull * (lowWide ? 5.0f : 4.0f) * heightScale;

            // Aim target locked onto front nose + lateral apex (rule-of-thirds) offset during drifts!
            const float targetNoseLeadU = 26.0f + extraDistU * 0.14f
                                          + targetDriftMag * (lowWide ? 54.0f : 44.0f)
                                          - g_nfsCamSmooth.brakePull * 6.0f;

            // Strong authentic NFS 19 Dutch camera roll during drifts (scaled by rollScale)
            float signedDrift = (orbLagRad != 0.0f) ? (-orbLagRad / 0.36f) : (slipRad * 2.5f);
            if (signedDrift < -1.35f) signedDrift = -1.35f;
            if (signedDrift > 1.35f) signedDrift = 1.35f;
            const float turnSig = (signedDrift * 0.68f + steer * 0.32f) * speedGate;
            const float maxRollDeg = (lowWide ? 11.5f : 7.5f) * rollScale;
            float targetRollDeg = -turnSig * maxRollDeg;
            if (targetRollDeg < -16.0f) targetRollDeg = -16.0f;
            if (targetRollDeg > 16.0f) targetRollDeg = 16.0f;

            // Punchy wide-angle speed FOV warp + live fovOffset tuning slider
            const float baseFovAdd = (lowWide ? 8.0f : 5.0f) + fovOffset;
            const float spdFovAdd = lowWide ? 12.0f : 10.0f;
            const float targetFovAdd = baseFovAdd
                                       + spdFovAdd * (spdNorm * 0.70f + throttle * spdNorm * 0.30f)
                                       - targetDriftMag * 2.5f
                                       - g_nfsCamSmooth.brakePull * 5.0f;

            // Snappy cinema-damped low-pass interpolation normalized by dt
            const float aPos = dtAlpha(0.16f);
            const float aAng = dtAlpha(0.18f);
            const float aFov = dtAlpha(0.12f);
            g_nfsCamSmooth.driftMag += (targetDriftMag - g_nfsCamSmooth.driftMag) * aAng;
            g_nfsCamSmooth.effDistU += (targetDistU - g_nfsCamSmooth.effDistU) * aPos;
            g_nfsCamSmooth.effHeightU += (targetHeightU - g_nfsCamSmooth.effHeightU) * aPos;
            g_nfsCamSmooth.noseLeadU += (targetNoseLeadU - g_nfsCamSmooth.noseLeadU) * aAng;
            g_nfsCamSmooth.rollDeg += (targetRollDeg - g_nfsCamSmooth.rollDeg) * aAng;
            g_nfsCamSmooth.fovAddDeg += (targetFovAdd - g_nfsCamSmooth.fovAddDeg) * aFov;
        }

        // Place camera directly behind carPos along -camHeadingFwd at exact effDistU.
        // Preserve RR3's terrain-following slope lift when stock cam rises above flat carY
        // on downhill crests so the low rear chase camera never clips into hills!
        const float camFwdX = -camFastSin(g_nfsCamSmooth.camHeadingRad);
        const float camFwdZ = -camFastCos(g_nfsCamSmooth.camHeadingRad);
        const float newCamX = carX - camFwdX * g_nfsCamSmooth.effDistU;
        const float newCamZ = carZ - camFwdZ * g_nfsCamSmooth.effDistU;
        const float stockLiftU = origY - carY;
        const float hillCompU = (stockLiftU > 62.0f) ? std::min(48.0f, (stockLiftU - 62.0f) * 0.75f) : 0.0f;
        const float newCamY = carY + g_nfsCamSmooth.effHeightU + hillCompU;

        // Apex / Rule-of-Thirds Look-At Lock: aim forward along noseLeadU AND slightly toward
        // the corner apex so the rear bumper shifts toward the outer third during big drifts!
        const float carRightX = -carFwdZ;
        const float carRightZ = carFwdX;
        float apexLateralU = -orbLagRad * (lowWide ? 48.0f : 38.0f) * swingScale * speedGate;
        if (apexLateralU < -42.0f) apexLateralU = -42.0f;
        if (apexLateralU > 42.0f) apexLateralU = 42.0f;
        const float noseX = carX + carFwdX * g_nfsCamSmooth.noseLeadU + carRightX * apexLateralU;
        const float noseZ = carZ + carFwdZ * g_nfsCamSmooth.noseLeadU + carRightZ * apexLateralU;
        const float aimDx = noseX - newCamX;
        const float aimDz = noseZ - newCamZ;
        const float aimHorizSq = aimDx * aimDx + aimDz * aimDz;
        if (aimHorizSq > 16.0f) {
            const float exactYawRad = camFastAtan2(-aimDx, -aimDz);
            const int32_t newYaw = static_cast<int32_t>(exactYawRad * kAnglePerRad);

            *pCamX = newCamX;
            *pCamY = newCamY;
            *pCamZ = newCamZ;
            *pYaw = newYaw;
            // Recompute gentle pitch offset when elevated on crests so car stays vertically centered.
            const float slopePitchDeg =
                (hillCompU > 1.0f)
                    ? -(camFastAtan2(hillCompU, std::sqrt(aimHorizSq)) * 57.2957795f * 0.55f)
                    : 0.0f;
            const float pitchAdjustDeg =
                (lowWide ? 0.9f : 0.4f) +
                g_nfsCamSmooth.brakePull * (lowWide ? 0.45f : 0.30f) +
                slopePitchDeg;
            *pPitch = origPitch + static_cast<int32_t>(pitchAdjustDeg * kAnglePerDeg);
            *pRoll = origRoll + static_cast<int32_t>(g_nfsCamSmooth.rollDeg * kAnglePerDeg);

            float newFov = origFov + g_nfsCamSmooth.fovAddDeg;
            if (newFov < 42.0f) newFov = 42.0f;
            if (newFov > 92.0f) newFov = 92.0f;
            *pFov = newFov;

            g_chaseCamActiveHits.fetch_add(1, std::memory_order_relaxed);
            g_camProbePtr.store(reinterpret_cast<uint64_t>(cam), std::memory_order_relaxed);
            g_camProbeDistMilli.store(static_cast<int>(g_nfsCamSmooth.effDistU * 1000.0f), std::memory_order_relaxed);
            g_camProbeHeightMilli.store(static_cast<int>(g_nfsCamSmooth.effHeightU * 1000.0f), std::memory_order_relaxed);
            g_camProbeFovMilli.store(static_cast<int>(newFov * 1000.0f), std::memory_order_relaxed);
            g_camProbeBrakePullMilli.store(static_cast<int>(g_nfsCamSmooth.brakePull * 1000.0f), std::memory_order_relaxed);
            g_camProbeDriftMilli.store(static_cast<int>(g_nfsCamSmooth.driftMag * 1000.0f), std::memory_order_relaxed);
            g_camProbeOrbLagMilliDeg.store(static_cast<int>(orbLagRad * 57295.7795f), std::memory_order_relaxed);
            g_camProbeCarYMilli.store(static_cast<int>((carY / 32.0f) * 1000.0f), std::memory_order_relaxed);
        }
    }

    g_origRaceCameraBuildMatrix(cam);

    // Restore stock camera fields immediately after RR3 builds its view/proj matrix!
    *pCamX = origX;
    *pCamY = origY;
    *pCamZ = origZ;
    *pYaw = origYaw;
    *pPitch = origPitch;
    *pRoll = origRoll;
    *pFov = origFov;
}

[[gnu::noinline]] void hookedStandardGridApply(void* self, void* gridPositions) {
    const int desired = g_customGridPosOverride.load(std::memory_order_relaxed);
    if (desired > 0 && self != nullptr) {
        const int total = *reinterpret_cast<const int32_t*>(
            static_cast<const uint8_t*>(self) + 0x28);
        int slot = desired;
        if (total > 0 && slot > total) {
            slot = total;
        }
        *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(self) + 0x2C) = slot;
        g_gridLastAppliedSlot.store(slot, std::memory_order_relaxed);
        g_gridLastTotalCars.store(total, std::memory_order_relaxed);
        g_gridApplyHits.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_origStandardGridApply != nullptr) {
        g_origStandardGridApply(self, gridPositions);
    }
}

[[gnu::noinline]] void hookedStandardGridPlace(void* self, int playerGridPos) {
    const int desired = g_customGridPosOverride.load(std::memory_order_relaxed);
    if (desired > 0 && self != nullptr) {
        const int total = *reinterpret_cast<const int32_t*>(
            static_cast<const uint8_t*>(self) + 0x28);
        int slot = desired;
        if (total > 0 && slot > total) {
            slot = total;
        }
        *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(self) + 0x2C) = slot;
        playerGridPos = slot;
        g_gridLastPlacedSlot.store(slot, std::memory_order_relaxed);
        g_gridLastTotalCars.store(total, std::memory_order_relaxed);
        g_gridPlaceHits.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_origStandardGridPlace != nullptr) {
        g_origStandardGridPlace(self, playerGridPos);
    }
}

// Timing & spline tracking state (guest input thread)
uint32_t g_cachedSplineGen = 0;
struct SplinePt2D {
    double x;
    double y;
    double cumM;
};
std::vector<SplinePt2D> g_splineLoop;
double g_splineTotalLenM = 0.0;
bool g_splineNegateY = true;
bool g_splineSignLocked = false;

bool g_hasPrevCarPos = false;
double g_prevCarX = 0.0;
double g_prevCarY = 0.0;
uint64_t g_prevSampleTick = 0;
float g_prevLapU = 0.0f;
bool g_hasPrevLapU = false;
uint64_t g_lapStartTick = 0;
double g_sectorStartSec = 0.0;
int g_currentSector = 0;  // 0=S1, 1=S2, 2=S3
int g_lastBinRecorded = -1;
float g_curLapBins[kTimeTrialGhostBins]{};
bool g_curLapBinFilled[kTimeTrialGhostBins]{};
int g_offTrackFrames = 0;

// Persistent records cache (up to 64 track:car combos)
constexpr int kMaxSavedRecords = 64;
TimeTrialRecord g_records[kMaxSavedRecords]{};
int g_recordCount = 0;
bool g_recordsLoaded = false;
TimeTrialRecord g_activeRecord{};

bool isReadableRange(uintptr_t addr, size_t size) {
    if (addr < 0x100000ULL || addr >= 0x0000800000000000ULL || size == 0) {
        return false;
    }
    if (addr + size < addr) return false;
    MemoryInfo info{};
    u32 pageInfo = 0;
    if (R_FAILED(svcQueryMemory(&info, &pageInfo, static_cast<u64>(addr)))) {
        return false;
    }
    const uint32_t type = info.type & MemState_Type;
    if (type == MemType_Unmapped || type == MemType_Reserved) return false;
    if ((info.perm & Perm_R) == 0) return false;
    return static_cast<uint64_t>(addr) >= info.addr &&
           static_cast<uint64_t>(addr) + size <= info.addr + info.size;
}

bool isWritableRange(uintptr_t addr, size_t size) {
    if (addr < 0x100000ULL || addr >= 0x0000800000000000ULL || size == 0) {
        return false;
    }
    if (addr + size < addr) return false;
    MemoryInfo info{};
    u32 pageInfo = 0;
    if (R_FAILED(svcQueryMemory(&info, &pageInfo, static_cast<u64>(addr)))) {
        return false;
    }
    const uint32_t type = info.type & MemState_Type;
    if (type == MemType_Unmapped || type == MemType_Reserved) return false;
    if ((info.perm & Perm_Rw) != Perm_Rw) return false;
    return static_cast<uint64_t>(addr) >= info.addr &&
           static_cast<uint64_t>(addr) + size <= info.addr + info.size;
}

// Safely read an Android NDK 64-bit libc++ std::string (SSO or long)
bool readGuestLibcxxString(uintptr_t strAddr, char* out, size_t outSize) {
    if (out == nullptr || outSize == 0) return false;
    out[0] = '\0';
    if (!isReadableRange(strAddr, 24)) return false;
    const auto* raw = reinterpret_cast<const uint8_t*>(strAddr);
    if ((raw[0] & 1u) == 0) {
        // Short string: byte 0 = (len << 1), bytes 1..23 = chars
        size_t len = static_cast<size_t>(raw[0] >> 1);
        if (len > 22) return false;
        if (len >= outSize) len = outSize - 1;
        for (size_t i = 0; i < len; ++i) {
            const uint8_t c = raw[1 + i];
            if (c < 0x20 || c > 0x7E) return false;
            out[i] = static_cast<char>(c);
        }
        out[len] = '\0';
        return len > 0;
    } else {
        // Long string: [0..7]=cap, [8..15]=len, [16..23]=ptr
        const uint64_t len = *reinterpret_cast<const uint64_t*>(strAddr + 8);
        const uintptr_t ptr = *reinterpret_cast<const uintptr_t*>(strAddr + 16);
        if (len == 0 || len > 256 || !isReadableRange(ptr, static_cast<size_t>(len))) {
            return false;
        }
        size_t copyLen = static_cast<size_t>(len);
        if (copyLen >= outSize) copyLen = outSize - 1;
        const auto* chars = reinterpret_cast<const uint8_t*>(ptr);
        for (size_t i = 0; i < copyLen; ++i) {
            if (chars[i] < 0x20 || chars[i] > 0x7E) return false;
            out[i] = static_cast<char>(chars[i]);
        }
        out[copyLen] = '\0';
        return copyLen > 0;
    }
}

const char* lookupCuratedTrackName(int id) {
    for (const auto& t : kCuratedTracks) {
        if (t.id == id) return t.name;
    }
    return nullptr;
}

void buildRecordKey(int trackId, char* out, size_t outSize) {
    const InstalledModInfo* tmod = modManagerActiveTrack();
    const InstalledModInfo* cmod = modManagerActiveCar();
    const bool trackIsMod = (tmod != nullptr && tmod->donorTrackId == trackId);
    const char* carTag = (cmod != nullptr && cmod->id[0] != '\0') ? cmod->id : "stock";
    if (trackIsMod) {
        std::snprintf(out, outSize, "mod_%s:%s", tmod->id, carTag);
    } else {
        std::snprintf(out, outSize, "track_%d:%s", trackId, carTag);
    }
}

void ensureSaveDir() {
    ::mkdir("sdmc:/switch", 0777);
    ::mkdir("sdmc:/switch/rr3-native-rehost", 0777);
    ::mkdir("sdmc:/switch/rr3-native-rehost/save", 0777);
}

void loadRecordsFromDisk() {
    if (g_recordsLoaded) return;
    g_recordsLoaded = true;
    g_recordCount = 0;
    std::FILE* fp = std::fopen(kTimeTrialRecordsPath, "rb");
    if (fp == nullptr) return;
    std::fseek(fp, 0, SEEK_END);
    const long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 512 * 1024) {
        std::fclose(fp);
        return;
    }
    std::vector<char> buf(static_cast<size_t>(sz) + 1, '\0');
    const size_t rd = std::fread(buf.data(), 1, static_cast<size_t>(sz), fp);
    std::fclose(fp);
    buf[rd] = '\0';

    // Simple line-oriented JSON record parser (each record written on 1 clean JSON line)
    const char* p = buf.data();
    while (*p != '\0' && g_recordCount < kMaxSavedRecords) {
        const char* keyPos = std::strstr(p, "\"key\":\"");
        if (keyPos == nullptr) break;
        const char* lineEnd = std::strchr(keyPos, '\n');
        if (lineEnd == nullptr) lineEnd = keyPos + std::strlen(keyPos);

        TimeTrialRecord rec{};
        rec.valid = true;
        const char* ks = keyPos + 7;
        const char* ke = std::strchr(ks, '"');
        if (ke == nullptr || ke > lineEnd) {
            p = (*lineEnd != '\0') ? (lineEnd + 1) : lineEnd;
            continue;
        }
        size_t klen = static_cast<size_t>(ke - ks);
        if (klen >= sizeof(rec.key)) klen = sizeof(rec.key) - 1;
        std::memcpy(rec.key, ks, klen);
        rec.key[klen] = '\0';

        auto parseDbl = [&](const char* field, double* out) {
            const char* fp2 = std::strstr(ke, field);
            if (fp2 != nullptr && fp2 < lineEnd) {
                *out = std::strtod(fp2 + std::strlen(field), nullptr);
            }
        };
        parseDbl("\"best\":", &rec.bestLapSec);
        parseDbl("\"s1\":", &rec.bestS1Sec);
        parseDbl("\"s2\":", &rec.bestS2Sec);
        parseDbl("\"s3\":", &rec.bestS3Sec);

        const char* bins = std::strstr(ke, "\"bins\":[");
        if (bins != nullptr && bins < lineEnd) {
            const char* bp = bins + 8;
            for (int i = 0; i < kTimeTrialGhostBins && bp < lineEnd && *bp != ']'; ++i) {
                char* nextPtr = nullptr;
                rec.ghostBinSec[i] = std::strtof(bp, &nextPtr);
                if (nextPtr == bp) break;
                bp = nextPtr;
                if (*bp == ',') ++bp;
            }
        }
        if (rec.bestLapSec > 1.0) {
            g_records[g_recordCount++] = rec;
        }
        p = (*lineEnd != '\0') ? (lineEnd + 1) : lineEnd;
    }
}

void saveRecordsToDisk() {
    ensureSaveDir();
    std::FILE* fp = std::fopen(kTimeTrialRecordsPath, "wb");
    if (fp == nullptr) return;
    std::fputs("{\n  \"records\": [\n", fp);
    for (int i = 0; i < g_recordCount; ++i) {
        const TimeTrialRecord& r = g_records[i];
        std::fprintf(fp,
                     "    {\"key\":\"%s\",\"best\":%.4f,\"s1\":%.4f,\"s2\":%.4f,\"s3\":%.4f,\"bins\":[",
                     r.key, r.bestLapSec, r.bestS1Sec, r.bestS2Sec, r.bestS3Sec);
        for (int b = 0; b < kTimeTrialGhostBins; ++b) {
            std::fprintf(fp, "%s%.3f", (b == 0 ? "" : ","), r.ghostBinSec[b]);
        }
        std::fprintf(fp, "]}%s\n", (i + 1 < g_recordCount) ? "," : "");
    }
    std::fputs("  ]\n}\n", fp);
    std::fclose(fp);
}

void upsertRecord(const TimeTrialRecord& rec) {
    loadRecordsFromDisk();
    for (int i = 0; i < g_recordCount; ++i) {
        if (std::strcmp(g_records[i].key, rec.key) == 0) {
            g_records[i] = rec;
            saveRecordsToDisk();
            return;
        }
    }
    if (g_recordCount < kMaxSavedRecords) {
        g_records[g_recordCount++] = rec;
    } else {
        g_records[kMaxSavedRecords - 1] = rec;
    }
    saveRecordsToDisk();
}

void removeRecordByKey(const char* key) {
    loadRecordsFromDisk();
    for (int i = 0; i < g_recordCount; ++i) {
        if (std::strcmp(g_records[i].key, key) == 0) {
            for (int j = i + 1; j < g_recordCount; ++j) {
                g_records[j - 1] = g_records[j];
            }
            --g_recordCount;
            saveRecordsToDisk();
            return;
        }
    }
}

void findRecordByKey(const char* key, TimeTrialRecord* out) {
    loadRecordsFromDisk();
    *out = TimeTrialRecord{};
    for (int i = 0; i < g_recordCount; ++i) {
        if (std::strcmp(g_records[i].key, key) == 0) {
            *out = g_records[i];
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Direct Guest TrackManager Enumeration & Solo Time Trial Launcher
// ---------------------------------------------------------------------------

uintptr_t resolveTrackManager(uintptr_t bias) {
    if (!isReadableRange(bias + kTrackManagerGotVa, sizeof(uintptr_t))) return 0;
    const uintptr_t cell = *reinterpret_cast<const uintptr_t*>(bias + kTrackManagerGotVa);
    if (!isReadableRange(cell, sizeof(uintptr_t))) return 0;
    const uintptr_t tm = *reinterpret_cast<const uintptr_t*>(cell);
    return isReadableRange(tm, 64) ? tm : 0;
}

void populateDefaultTracksLocked() {
    g_trackCount = 0;
    const InstalledModInfo* activeMod = modManagerActiveTrack();
    for (const auto& t : kCuratedTracks) {
        if (g_trackCount >= kMaxTimeTrialTracks) break;
        TimeTrialTrackEntry& e = g_tracks[g_trackCount++];
        e.trackId = t.id;
        if (activeMod != nullptr && activeMod->donorTrackId == t.id) {
            e.isModOverride = true;
            std::snprintf(e.name, sizeof(e.name), "[AC MOD] %s", activeMod->name);
        } else {
            e.isModOverride = false;
            std::snprintf(e.name, sizeof(e.name), "%s", t.name);
        }
    }
}

void enumerateTracksFromGuestLocked() {
    if (!loaderMainImageMapped()) {
        if (g_trackCount == 0) populateDefaultTracksLocked();
        return;
    }
    const uintptr_t bias = resolveMainImageLoadBias();
    if (bias == 0) {
        if (g_trackCount == 0) populateDefaultTracksLocked();
        return;
    }
    const uintptr_t tm = resolveTrackManager(bias);
    if (tm == 0) {
        if (g_trackCount == 0) populateDefaultTracksLocked();
        return;
    }
    const uintptr_t vecBegin = *reinterpret_cast<const uintptr_t*>(tm + 16);
    const uintptr_t vecEnd = *reinterpret_cast<const uintptr_t*>(tm + 24);
    if (vecBegin == 0 || vecEnd <= vecBegin || (vecEnd - vecBegin) > 2048 * sizeof(uintptr_t)) {
        if (g_trackCount == 0) populateDefaultTracksLocked();
        return;
    }
    const size_t count = (vecEnd - vecBegin) / sizeof(uintptr_t);
    if (!isReadableRange(vecBegin, count * sizeof(uintptr_t))) {
        if (g_trackCount == 0) populateDefaultTracksLocked();
        return;
    }

    using ProtectedGetFn = int (*)(uintptr_t);
    auto getProtectedInt = reinterpret_cast<ProtectedGetFn>(bias + kProtectedIntGetVa);
    const InstalledModInfo* activeMod = modManagerActiveTrack();

    TimeTrialTrackEntry temp[kMaxTimeTrialTracks]{};
    int found = 0;
    {
        GuestTlsScope tls;
        for (size_t i = 0; i < count && found < kMaxTimeTrialTracks; ++i) {
            const uintptr_t td = *reinterpret_cast<const uintptr_t*>(vecBegin + i * 8);
            if (!isReadableRange(td, 0xB8)) continue;
            const int tid = getProtectedInt(td + 0x30);
            if (tid < 0 || tid > 5000) continue;

            // Avoid duplicate IDs
            bool dup = false;
            for (int k = 0; k < found; ++k) {
                if (temp[k].trackId == tid) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;

            TimeTrialTrackEntry& e = temp[found++];
            e.trackId = tid;
            if (activeMod != nullptr && activeMod->donorTrackId == tid) {
                e.isModOverride = true;
                std::snprintf(e.name, sizeof(e.name), "[AC MOD] %s", activeMod->name);
                continue;
            }
            e.isModOverride = false;
            char rawName[64]{};
            char rawVar[48]{};
            char rawTod[32]{};
            const bool hasN = readGuestLibcxxString(td + 24, rawName, sizeof(rawName));
            const bool hasV = readGuestLibcxxString(td + 128, rawVar, sizeof(rawVar));
            const bool hasTodStr = readGuestLibcxxString(td + 0x98, rawTod, sizeof(rawTod));
            const int32_t todEnum = *reinterpret_cast<const int32_t*>(td + 0x0C);
            if (hasN) std::snprintf(e.rawVenue, sizeof(e.rawVenue), "%s", rawName);
            if (hasV) std::snprintf(e.rawVariant, sizeof(e.rawVariant), "%s", rawVar);

            auto prettyWord = [](char* s) {
                bool cap = true;
                for (char* p = s; *p != '\0'; ++p) {
                    if (*p == '_' || *p == '-') {
                        *p = ' ';
                        cap = true;
                    } else if (cap && std::islower(static_cast<unsigned char>(*p))) {
                        *p = static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
                        cap = false;
                    } else {
                        cap = (*p == ' ');
                    }
                }
                if (std::strcmp(s, "Gp") == 0) std::snprintf(s, 8, "GP");
                else if (std::strcmp(s, "F1") == 0) std::snprintf(s, 8, "F1");
            };
            if (hasN) prettyWord(rawName);
            if (hasV) prettyWord(rawVar);

            const char* todLabel = nullptr;
            if (hasTodStr && rawTod[0] != '\0') {
                if (std::strstr(rawTod, "night") != nullptr || std::strstr(rawTod, "Night") != nullptr) todLabel = "Night";
                else if (std::strstr(rawTod, "sunset") != nullptr || std::strstr(rawTod, "Sunset") != nullptr ||
                         std::strstr(rawTod, "evening") != nullptr || std::strstr(rawTod, "Evening") != nullptr) todLabel = "Sunset";
                else if (std::strstr(rawTod, "dawn") != nullptr || std::strstr(rawTod, "Dawn") != nullptr) todLabel = "Dawn";
                else if (std::strstr(rawTod, "morning") != nullptr || std::strstr(rawTod, "Morning") != nullptr) todLabel = "Morning";
                else if (std::strstr(rawTod, "afternoon") != nullptr || std::strstr(rawTod, "Afternoon") != nullptr) todLabel = "Afternoon";
                else if (std::strstr(rawTod, "overcast") != nullptr || std::strstr(rawTod, "Overcast") != nullptr) todLabel = "Overcast";
                else if (std::strstr(rawTod, "noon") != nullptr || std::strstr(rawTod, "Noon") != nullptr ||
                         std::strstr(rawTod, "day") != nullptr || std::strstr(rawTod, "Day") != nullptr) todLabel = "Day";
            } else {
                static constexpr const char* kTodNames[7] = {
                    "Day", "Dawn", "Morning", "Afternoon", "Sunset", "Night", "Overcast"
                };
                if (todEnum >= 0 && todEnum < 7) todLabel = kTodNames[todEnum];
            }

            const char* curated = lookupCuratedTrackName(tid);
            if (curated != nullptr) {
                if (todLabel != nullptr) {
                    std::snprintf(e.name, sizeof(e.name), "%s (%s)", curated, todLabel);
                } else {
                    std::snprintf(e.name, sizeof(e.name), "%s", curated);
                }
            } else if (hasN && hasV && todLabel != nullptr) {
                std::snprintf(e.name, sizeof(e.name), "%s - %s (%s)", rawName, rawVar, todLabel);
            } else if (hasN && hasV) {
                std::snprintf(e.name, sizeof(e.name), "%s - %s", rawName, rawVar);
            } else if (hasN && todLabel != nullptr) {
                std::snprintf(e.name, sizeof(e.name), "%s (%s)", rawName, todLabel);
            } else if (hasN) {
                std::snprintf(e.name, sizeof(e.name), "%s", rawName);
            } else {
                std::snprintf(e.name, sizeof(e.name), "Track #%d", tid);
            }
        }
    }

    if (found > 0) {
        // Put active AC track mod (or Brands Hatch Indy ID 22) first for instant access!
        const int priorityId =
            (activeMod != nullptr && activeMod->donorTrackId >= 0) ? activeMod->donorTrackId : 22;
        int prioIdx = -1;
        for (int i = 0; i < found; ++i) {
            if (temp[i].trackId == priorityId) {
                prioIdx = i;
                break;
            }
        }
        if (prioIdx > 0) {
            TimeTrialTrackEntry top = temp[prioIdx];
            for (int i = prioIdx; i > 0; --i) temp[i] = temp[i - 1];
            temp[0] = top;
        }
        for (int i = 0; i < found; ++i) g_tracks[i] = temp[i];
        g_trackCount = found;
        g_tracksEnumeratedLive = true;
    } else if (g_trackCount == 0) {
        populateDefaultTracksLocked();
    }
}

// Read a CarDesc's exact vehicle asset folder name via *(CarDesc + 0x670) + 0x8
// (verified from CarVisual::Load 0x156B2A8 -> 0xC8F9A4).
bool readCarDescFolderName(uintptr_t carDesc, char* out, size_t outSize) {
    if (out == nullptr || outSize == 0) return false;
    out[0] = '\0';
    if (!isReadableRange(carDesc + 0x670, sizeof(uintptr_t))) return false;
    const uintptr_t modelDesc = *reinterpret_cast<const uintptr_t*>(carDesc + 0x670);
    if (isReadableRange(modelDesc + 0x08, 24) &&
        readGuestLibcxxString(modelDesc + 0x08, out, outSize)) {
        return true;
    }
    if (isReadableRange(carDesc + 0xD8, 24) &&
        readGuestLibcxxString(carDesc + 0xD8, out, outSize)) {
        return true;
    }
    return false;
}

bool carDescMatchesDonor(uintptr_t carDesc, const char* donor,
                         char* matchedFolder, size_t matchedSize) {
    if (carDesc == 0 || donor == nullptr || donor[0] == '\0') return false;
    char folder[96]{};
    if (readCarDescFolderName(carDesc, folder, sizeof(folder))) {
        if (std::strcmp(folder, donor) == 0 || std::strstr(folder, donor) != nullptr) {
            if (matchedFolder != nullptr && matchedSize > 0) {
                std::snprintf(matchedFolder, matchedSize, "%s", folder);
            }
            return true;
        }
    }
    char cname[96]{};
    if (isReadableRange(carDesc + 0xD8, 24) &&
        readGuestLibcxxString(carDesc + 0xD8, cname, sizeof(cname)) &&
        std::strstr(cname, donor) != nullptr) {
        if (matchedFolder != nullptr && matchedSize > 0) {
            std::snprintf(matchedFolder, matchedSize, "%s", cname);
        }
        return true;
    }
    return false;
}

// Find an owned CarInstance* in CarMarket matching donor string (e.g. "2000_nissan_silvias15").
uintptr_t findOwnedCarInstanceByDonor(uintptr_t carMarket, uintptr_t bias,
                                      const char* donor,
                                      char* matchedFolder, size_t matchedSize) {
    if (donor == nullptr || donor[0] == '\0' || !isReadableRange(carMarket, 0x300)) {
        return 0;
    }
    const uintptr_t vecBegin = *reinterpret_cast<const uintptr_t*>(carMarket + 152);
    const uintptr_t vecEnd = *reinterpret_cast<const uintptr_t*>(carMarket + 160);
    if (vecBegin == 0 || vecEnd <= vecBegin || (vecEnd - vecBegin) > 2048 * 24) {
        return 0;
    }
    const size_t n = (vecEnd - vecBegin) / 24;
    if (!isReadableRange(vecBegin, n * 24)) return 0;

    using GetCarDescFn = uintptr_t (*)(uintptr_t);
    auto getCarDesc = reinterpret_cast<GetCarDescFn>(bias + kGetCarDescVa);

    for (size_t i = 0; i < n; ++i) {
        const uintptr_t car = *reinterpret_cast<const uintptr_t*>(vecBegin + i * 24);
        if (!isReadableRange(car, 0xE0)) continue;
        const uintptr_t desc = getCarDesc(car);
        if (carDescMatchesDonor(desc, donor, matchedFolder, matchedSize)) {
            return car;
        }
        char s1[96]{};
        char s2[96]{};
        if ((readGuestLibcxxString(car + 0x50, s1, sizeof(s1)) && std::strstr(s1, donor) != nullptr) ||
            (readGuestLibcxxString(car + 0x68, s2, sizeof(s2)) && std::strstr(s2, donor) != nullptr)) {
            if (matchedFolder != nullptr && matchedSize > 0) {
                std::snprintf(matchedFolder, matchedSize, "%s", donor);
            }
            return car;
        }
    }
    return 0;
}

// Find an owned CarInstance* in CarMarket matching an exact CarDesc* pointer.
uintptr_t findOwnedCarInstanceByDesc(uintptr_t carMarket, uintptr_t bias,
                                     uintptr_t targetDesc) {
    if (targetDesc == 0 || !isReadableRange(carMarket, 0x300)) return 0;
    const uintptr_t vecBegin = *reinterpret_cast<const uintptr_t*>(carMarket + 152);
    const uintptr_t vecEnd = *reinterpret_cast<const uintptr_t*>(carMarket + 160);
    if (vecBegin == 0 || vecEnd <= vecBegin || (vecEnd - vecBegin) > 2048 * 24) return 0;
    const size_t n = (vecEnd - vecBegin) / 24;
    if (!isReadableRange(vecBegin, n * 24)) return 0;
    using GetCarDescFn = uintptr_t (*)(uintptr_t);
    auto getCarDesc = reinterpret_cast<GetCarDescFn>(bias + kGetCarDescVa);
    for (size_t i = 0; i < n; ++i) {
        const uintptr_t car = *reinterpret_cast<const uintptr_t*>(vecBegin + i * 24);
        if (!isReadableRange(car, 0xE0)) continue;
        if (getCarDesc(car) == targetDesc) return car;
    }
    return 0;
}

// Fallback search across the global CarDatabase (all 500+ RR3 cars, even unowned when unlock_all=0).
uintptr_t findCarDescInDatabaseByDonor(uintptr_t bias, const char* donor,
                                       char* matchedFolder, size_t matchedSize) {
    if (donor == nullptr || donor[0] == '\0') return 0;
    if (!isReadableRange(bias + kCarDatabaseGotVa, sizeof(uintptr_t))) return 0;
    const uintptr_t cell = *reinterpret_cast<const uintptr_t*>(bias + kCarDatabaseGotVa);
    if (!isReadableRange(cell, sizeof(uintptr_t))) return 0;
    const uintptr_t db = *reinterpret_cast<const uintptr_t*>(cell);
    if (!isReadableRange(db + 248, 16)) return 0;

    const uintptr_t vecBegin = *reinterpret_cast<const uintptr_t*>(db + 248);
    const uintptr_t vecEnd = *reinterpret_cast<const uintptr_t*>(db + 256);
    if (vecBegin == 0 || vecEnd <= vecBegin || (vecEnd - vecBegin) > 4096 * sizeof(uintptr_t)) {
        return 0;
    }
    const size_t n = (vecEnd - vecBegin) / sizeof(uintptr_t);
    if (!isReadableRange(vecBegin, n * sizeof(uintptr_t))) return 0;

    for (size_t i = 0; i < n; ++i) {
        const uintptr_t desc = *reinterpret_cast<const uintptr_t*>(vecBegin + i * sizeof(uintptr_t));
        if (!isReadableRange(desc, 0x680)) continue;
        if (carDescMatchesDonor(desc, donor, matchedFolder, matchedSize)) {
            return desc;
        }
    }
    return 0;
}

bool ensureCustomGridHookInstalled(uintptr_t bias, unsigned long long frame) {
    if (g_customGridHookInstalled) {
        return true;
    }
    if (bias == 0) {
        return false;
    }
    const uintptr_t expectedApply = bias + kStdGridApplyOrigVa;
    const uintptr_t expectedPlace = bias + kStdGridPlaceOrigVa;
    int patchedSlots = 0;
    int lastRc = 0;
    uint32_t lastPerm = 0;

    auto tryPatchSlot = [&](uintptr_t slotVa, uintptr_t expectedTarget, uintptr_t hookTarget) {
        const uintptr_t addr = bias + slotVa;
        if (!isReadableRange(addr, sizeof(uintptr_t))) {
            return;
        }
        const auto* roCell = reinterpret_cast<const uintptr_t*>(addr);
        if (*roCell == hookTarget) {
            ++patchedSlots;
            return;
        }
        if (*roCell != expectedTarget) {
            return;
        }
        // Prefer the loader's permanent Perm_Rw owner alias (multi_dso_linker.cpp)
        // because .data.rel.ro is coalesced into the Perm_Rx slave alias on Switch!
        void* const alias = guestCodeWritableAddress(addr);
        if (alias != nullptr) {
            auto* rwCell = reinterpret_cast<uintptr_t*>(alias);
            __atomic_store_n(rwCell, hookTarget, __ATOMIC_RELEASE);
            armDCacheFlush(alias, sizeof(uintptr_t));
            lastPerm = 0xAAu;  // sentinel: patched via Perm_Rw owner alias
            ++patchedSlots;
            return;
        }
        MemoryInfo info{};
        u32 pageInfo = 0;
        if (R_FAILED(svcQueryMemory(&info, &pageInfo, static_cast<u64>(addr)))) {
            return;
        }
        lastPerm = info.perm;
        bool flippedRw = false;
        void* const page = reinterpret_cast<void*>(addr & ~static_cast<uintptr_t>(0xFFFULL));
        if ((info.perm & Perm_W) == 0) {
            const Result rc = svcSetMemoryPermission(page, 0x1000ULL, Perm_Rw);
            lastRc = static_cast<int>(rc);
            if (R_FAILED(rc)) {
                return;
            }
            flippedRw = true;
        }
        __atomic_store_n(reinterpret_cast<uintptr_t*>(addr), hookTarget, __ATOMIC_RELEASE);
        ++patchedSlots;
        if (flippedRw) {
            (void)svcSetMemoryPermission(page, 0x1000ULL, info.perm);
        }
    };

    g_origStandardGridApply = reinterpret_cast<GridApplyFn>(expectedApply);
    g_origStandardGridPlace = reinterpret_cast<GridPlaceFn>(expectedPlace);

    tryPatchSlot(kStdGridVtApplySlotVa, expectedApply,
                 reinterpret_cast<uintptr_t>(&hookedStandardGridApply));
    tryPatchSlot(kStdGridVtPlaceSlotVa, expectedPlace,
                 reinterpret_cast<uintptr_t>(&hookedStandardGridPlace));
    tryPatchSlot(kMlGridVtApplySlotVa, expectedApply,
                 reinterpret_cast<uintptr_t>(&hookedStandardGridApply));
    tryPatchSlot(kMlGridVtPlaceSlotVa, expectedPlace,
                 reinterpret_cast<uintptr_t>(&hookedStandardGridPlace));

    {
        char diag[200];
        std::snprintf(diag, sizeof(diag),
                      "patched=%d perm=0x%x rc=%d std_vt=0x%llx apply_orig=0x%llx place_orig=0x%llx",
                      patchedSlots, lastPerm, lastRc,
                      static_cast<unsigned long long>(bias + kStdGridVtApplySlotVa),
                      static_cast<unsigned long long>(expectedApply),
                      static_cast<unsigned long long>(expectedPlace));
        appendGuestBootLine(kTimeTrialLogPath, "custom-grid-hook-installed", frame,
                            static_cast<unsigned long long>(patchedSlots), diag);
    }
    if (patchedSlots > 0) {
        g_customGridHookInstalled = true;
        return true;
    }
    return false;
}

}  // namespace

void timeTrialGetCustomGridHooks(uintptr_t* outApplyHook, uintptr_t* outPlaceHook) {
    if (outApplyHook != nullptr) {
        *outApplyHook = reinterpret_cast<uintptr_t>(&hookedStandardGridApply);
    }
    if (outPlaceHook != nullptr) {
        *outPlaceHook = reinterpret_cast<uintptr_t>(&hookedStandardGridPlace);
    }
}

void timeTrialNotifyCustomGridPreSealed(uintptr_t origApplyAddr, uintptr_t origPlaceAddr,
                                        int patchedSlots) {
    g_origStandardGridApply = reinterpret_cast<GridApplyFn>(origApplyAddr);
    g_origStandardGridPlace = reinterpret_cast<GridPlaceFn>(origPlaceAddr);
    if (patchedSlots > 0) {
        g_customGridHookInstalled = true;
    }
}

void timeTrialGetChaseCamHook(uintptr_t* outBuildMatrixHook) {
    if (outBuildMatrixHook != nullptr) {
        *outBuildMatrixHook = reinterpret_cast<uintptr_t>(&hookedRaceCameraBuildMatrix);
    }
}

void timeTrialNotifyChaseCamPreSealed(uintptr_t origBuildMatrixAddr, int patchedSlots) {
    g_origRaceCameraBuildMatrix = reinterpret_cast<RaceCamBuildMatrixFn>(origBuildMatrixAddr);
    if (patchedSlots > 0) {
        g_chaseCamHookInstalled = true;
    }
}

void timeTrialSetLiveSteerInput(float steerNorm, float throttleNorm, float brakeNorm) {
    auto toMilli = [](float v, float lo, float hi) -> int {
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        return static_cast<int>(v * 1000.0f);
    };
    g_camSteerMilli.store(toMilli(steerNorm, -1.0f, 1.0f), std::memory_order_relaxed);
    g_camThrottleMilli.store(toMilli(throttleNorm, 0.0f, 1.0f), std::memory_order_relaxed);
    g_camBrakeMilli.store(toMilli(brakeNorm, 0.0f, 1.0f), std::memory_order_relaxed);
}

int timeTrialLiveSurfaceType() {
    return g_liveSurfaceTypeAtomic.load(std::memory_order_relaxed);
}

float timeTrialLiveLooseFraction() {
    return static_cast<float>(g_liveLooseFracMilli.load(std::memory_order_relaxed)) * 0.001f;
}

bool timeTrialLiveOnKerb() {
    return g_liveOnKerbAtomic.load(std::memory_order_relaxed) != 0;
}

float timeTrialLiveSteerAxis() {
    return static_cast<float>(g_camSteerMilli.load(std::memory_order_relaxed)) * 0.001f;
}

namespace {

// Safe live Drafting / Slipstreaming Tweakables controller (GOT 0x1F6D670, stride 0x78).
// Snapshots stock bytes on first mutation and restores them cleanly on MainMenu/Career return!
void applyDraftingTweakables(uintptr_t bias, bool enableDrafting, bool restoreStock,
                             unsigned long long frame) {
    if (bias == 0 || !isReadableRange(bias + kTweakablesGotVa, sizeof(uintptr_t))) {
        return;
    }
    const uintptr_t vecSlot = *reinterpret_cast<const uintptr_t*>(bias + kTweakablesGotVa);
    if (!isReadableRange(vecSlot, sizeof(uintptr_t))) return;
    const uintptr_t arr = *reinterpret_cast<const uintptr_t*>(vecSlot);
    if (arr == 0 || !isReadableRange(arr, 700 * kTweakableEntryStride)) return;

    auto readBool = [&](int id, uint8_t fallback) -> uint8_t {
        const uintptr_t entry = arr + static_cast<uintptr_t>(id) * kTweakableEntryStride;
        if (!isReadableRange(entry + kTweakableValOff, 16)) return fallback;
        return *reinterpret_cast<const uint8_t*>(entry + kTweakableValOff);
    };
    auto writeBool = [&](int id, uint8_t val) {
        const uintptr_t entry = arr + static_cast<uintptr_t>(id) * kTweakableEntryStride;
        if (!isWritableRange(entry + kTweakableValOff, 16)) return;
        *reinterpret_cast<uint8_t*>(entry + kTweakableValOff) = val;
        const uintptr_t ptr = *reinterpret_cast<const uintptr_t*>(entry + kTweakableValPtrOff);
        if (ptr != 0 && ptr != entry + kTweakableValOff && isWritableRange(ptr, 1)) {
            *reinterpret_cast<uint8_t*>(ptr) = val;
        }
    };

    if (!g_draftTweakSaved) {
        g_draftOrig234 = readBool(kTweakIdSlipstreaming, 1);
        g_draftOrig235 = readBool(kTweakIdSlipstreamingAllModes, 0);
        g_draftOrig650 = readBool(kTweakIdNascarSlipstream, 1);
        g_draftOrig664 = readBool(kTweakIdNascarBlueHud, 0);
        g_draftTweakSaved = true;
    }

    if (restoreStock) {
        if (!g_draftTweakActive) return;
        writeBool(kTweakIdSlipstreaming, g_draftOrig234);
        writeBool(kTweakIdSlipstreamingAllModes, g_draftOrig235);
        writeBool(kTweakIdNascarSlipstream, g_draftOrig650);
        writeBool(kTweakIdNascarBlueHud, g_draftOrig664);
        g_draftTweakActive = false;
        appendGuestBootLine(kTimeTrialLogPath, "custom-drafting-restored", frame, 0, "stock=1");
        return;
    }

    const uint8_t v = enableDrafting ? 1u : 0u;
    writeBool(kTweakIdSlipstreaming, v);
    writeBool(kTweakIdSlipstreamingAllModes, v);
    writeBool(kTweakIdNascarSlipstream, v);
    writeBool(kTweakIdNascarBlueHud, v);
    g_draftTweakActive = true;
    char diag[96];
    std::snprintf(diag, sizeof(diag), "drafting=%d orig=[%u,%u,%u,%u]",
                  enableDrafting ? 1 : 0, g_draftOrig234, g_draftOrig235,
                  g_draftOrig650, g_draftOrig664);
    appendGuestBootLine(kTimeTrialLogPath, "custom-drafting-applied", frame, 0, diag);
}

// Resolve a valid CarDesc* from CarDatabase by numeric Car ID (0xC5C514).
bool isValidCarIdInDatabase(uintptr_t bias, int32_t carId) {
    if (carId < 0 || carId > 4096) return false;
    if (!isReadableRange(bias + kCarDatabaseGotVa, sizeof(uintptr_t))) return false;
    const uintptr_t cell = *reinterpret_cast<const uintptr_t*>(bias + kCarDatabaseGotVa);
    if (!isReadableRange(cell, sizeof(uintptr_t))) return false;
    const uintptr_t db = *reinterpret_cast<const uintptr_t*>(cell);
    if (!isReadableRange(db + 0xF8, 32)) return false;
    using GetByIdFn = uintptr_t (*)(uintptr_t, int32_t, int32_t);
    auto getById = reinterpret_cast<GetByIdFn>(bias + kCarDbGetDescByIdVa);
    const uintptr_t desc = getById(db, carId, 0);
    return desc != 0 && isReadableRange(desc, 0x680);
}

// Apply opponent car roster across all 42 RacerInfo slots (rm + i*0x180) right after populateOpps().
// Must be called inside GuestTlsScope!
int applyCustomOpponentRoster(uintptr_t rm, uintptr_t bias, int32_t playerCarId,
                              int oppPreset, const char* customIdsCsv,
                              int* outUniqueCount) {
    if (outUniqueCount != nullptr) *outUniqueCount = 0;
    if (oppPreset <= 0 || rm == 0 || !isWritableRange(rm + 0x1D8, 42 * 0x180)) {
        return 0;
    }

    int32_t pool[32]{};
    int poolCount = 0;
    auto pushUnique = [&](int32_t cid) {
        if (poolCount >= 32 || cid < 0) return;
        for (int k = 0; k < poolCount; ++k) {
            if (pool[k] == cid) return;
        }
        pool[poolCount++] = cid;
    };

    if (oppPreset == 1) {
        // One-Make Spec Race: every AI drives the exact same car as the player!
        if (playerCarId >= 0) pushUnique(playerCarId);
    } else if (oppPreset == 2 || oppPreset == 3) {
        static constexpr const char* kGt3Folders[] = {
            "porsche_911_gt3_r", "ferrari_488_gt3", "mercedes_amg_gt3",
            "mclaren_720s_gt3", "audi_r8_lms", "bmw_m4_gt3",
            "lamborghini_huracan_gt3", "aston_martin_vantage_gt3",
            "corvette_c8r", "ford_gt_lm", "porsche_911_rsr", "ferrari_488_gte",
        };
        static constexpr const char* kHyperFolders[] = {
            "bugatti_bolide", "koenigsegg_jesko", "porsche_919_hybrid",
            "mclaren_senna", "pagani_huayra", "ferrari_fxx_k",
            "aston_martin_valkyrie", "lotus_evija", "rimac_nevera",
            "audi_r18", "bugatti_chiron", "koenigsegg_agera",
        };
        const char* const* list = (oppPreset == 2) ? kGt3Folders : kHyperFolders;
        const size_t listLen = (oppPreset == 2)
                                   ? (sizeof(kGt3Folders) / sizeof(kGt3Folders[0]))
                                   : (sizeof(kHyperFolders) / sizeof(kHyperFolders[0]));
        for (size_t i = 0; i < listLen; ++i) {
            const uintptr_t desc = findCarDescInDatabaseByDonor(bias, list[i], nullptr, 0);
            if (desc != 0 && isReadableRange(desc, 8)) {
                const int32_t cid = *reinterpret_cast<const int32_t*>(desc);
                if (cid >= 0 && cid <= 4096) pushUnique(cid);
            }
        }
        if (poolCount == 0 && playerCarId >= 0) pushUnique(playerCarId);
    } else if (oppPreset == 4) {
        // Custom Car IDs CSV (e.g. "609,155,156,6,2"), validated live against CarDatabase
        const char* p = (customIdsCsv != nullptr && customIdsCsv[0] != '\0')
                            ? customIdsCsv
                            : "609,155,156,6,2";
        while (*p != '\0' && poolCount < 32) {
            while (*p != '\0' && (*p < '0' || *p > '9')) ++p;
            if (*p == '\0') break;
            char* next = nullptr;
            const long v = std::strtol(p, &next, 10);
            if (next == p) break;
            p = next;
            if (v >= 0 && v <= 4096 && isValidCarIdInDatabase(bias, static_cast<int32_t>(v))) {
                pushUnique(static_cast<int32_t>(v));
            }
        }
        if (poolCount == 0 && playerCarId >= 0) pushUnique(playerCarId);
    }

    if (poolCount <= 0) return 0;
    for (int i = 0; i < 42; ++i) {
        const uintptr_t slot = rm + static_cast<uintptr_t>(i) * 0x180ULL;
        const int32_t cid = pool[i % poolCount];
        *reinterpret_cast<int32_t*>(slot + 0x26C) = cid;
        *reinterpret_cast<uint8_t*>(slot + 0x2C8) = 0;
        *reinterpret_cast<int32_t*>(slot + 0x2CC) = cid;
        *reinterpret_cast<int32_t*>(slot + 0x2D0) = 0;
    }
    if (outUniqueCount != nullptr) *outUniqueCount = poolCount;
    return 42;
}

inline const char* ttLoc4(platform::OverlayLanguage lang,
                          const char* zhS, const char* zhT,
                          const char* en, const char* ja) {
    switch (lang) {
        case platform::OverlayLanguage::ZhHant: return zhT;
        case platform::OverlayLanguage::En:     return en;
        case platform::OverlayLanguage::Ja:     return ja;
        case platform::OverlayLanguage::ZhHans:
        default:                                return zhS;
    }
}

const char* customRaceModeShortTag(int raceMode) {
    const platform::OverlayLanguage lang =
        platform::effectiveOverlayLanguage(switchPlatformSettings());
    switch (raceMode) {
        case 0: return ttLoc4(lang, "计时", "計時", "TT", "TT");
        case 1: return ttLoc4(lang, "单圈", "單圈", "TT1", "1周");
        case 2: return ttLoc4(lang, "正赛", "正賽", "CUP", "レース");
        case 3: return ttLoc4(lang, "淘汰", "淘汰", "ELIM", "淘汰");
        case 4: return ttLoc4(lang, "对决", "對決", "H2H", "1対1");
        case 5: return ttLoc4(lang, "耐力", "耐力", "ENDUR", "耐久");
        case 6: return ttLoc4(lang, "极速", "極速", "SPDREC", "最高速");
        case 7: return ttLoc4(lang, "绕桩", "繞樁", "AUTOX", "オートX");
        case 8: return ttLoc4(lang, "测速", "測速", "SPDSNP", "区間速");
        case 9: return ttLoc4(lang, "追击", "追擊", "HUNTER", "ハンター");
        case 10: return ttLoc4(lang, "自由", "自由", "FREE", "フリー");
        default: return ttLoc4(lang, "赛事", "賽事", "RACE", "レース");
    }
}

bool executeDirectCustomRaceLaunch(int trackId, int raceMode, int laps,
                                   int numOpponents, int startingGridPos,
                                   bool autoPickModCar, bool draftingEnabled,
                                   int opponentPreset, const char* opponentIdsCsv,
                                   unsigned long long frame) {
    if (!loaderMainImageMapped()) return false;
    const uintptr_t bias = resolveMainImageLoadBias();
    const uintptr_t G = raceStateResolveGlobal();
    if (bias == 0 || G == 0 || !isWritableRange(G, 0x13000)) {
        return false;
    }
    const uintptr_t tm = resolveTrackManager(bias);
    if (tm == 0) return false;

    const int mode = (raceMode < 0 || raceMode >= platform::kCustomRaceModeCount) ? 0 : raceMode;
    const bool continuousHotlap = (mode == 0);
    const bool isSoloTtMode = (mode == 0 || mode == 1);

    int32_t gameMode = kGameModeSandbox;
    int effOpps = 0;
    int effLaps = 1;
    bool useGridHook = false;
    switch (mode) {
        case 0:  // Hotlap Time Trial (continuous)
            gameMode = kGameModeSandbox;
            effOpps = 0;
            effLaps = 99;
            break;
        case 1:  // 1-Lap Time Trial
            gameMode = kGameModeTimeTrial;
            effOpps = 0;
            effLaps = 1;
            break;
        case 2:  // Cup
            gameMode = kGameModeCup;
            effOpps = (numOpponents < 1) ? 1 : (numOpponents > 21 ? 21 : numOpponents);
            effLaps = (laps < 1) ? 1 : (laps > 99 ? 99 : laps);
            useGridHook = true;
            break;
        case 3:  // Elimination
            gameMode = kGameModeElimination;
            effOpps = (numOpponents < 2) ? 2 : (numOpponents > 21 ? 21 : numOpponents);
            effLaps = (laps < 1) ? 3 : (laps > 99 ? 99 : laps);
            useGridHook = true;
            break;
        case 4:  // Head-to-Head
            gameMode = kGameModeHeadToHead;
            effOpps = 1;
            effLaps = (laps < 1) ? 1 : (laps > 99 ? 99 : laps);
            useGridHook = true;
            break;
        case 5:  // Endurance
            gameMode = kGameModeEndurance;
            effOpps = (numOpponents < 1) ? 7 : (numOpponents > 21 ? 21 : numOpponents);
            effLaps = (laps < 1) ? 5 : (laps > 99 ? 99 : laps);
            break;
        case 6:  // Speed Record
            gameMode = kGameModeSpeedRecord;
            effOpps = 0;
            effLaps = (laps < 1) ? 2 : (laps > 99 ? 99 : laps);
            break;
        case 7:  // Autocross
            gameMode = kGameModeAutocross;
            effOpps = 0;
            effLaps = 1;
            break;
        case 8:  // Speed Snap
            gameMode = kGameModeSpeedSnap;
            effOpps = 0;
            effLaps = 1;
            break;
        case 9:  // Hunter
            gameMode = kGameModeHunter;
            effOpps = 1;
            effLaps = 1;
            break;
        case 10: // Sandbox Free Run
            gameMode = kGameModeSandbox;
            effOpps = (numOpponents < 0) ? 0 : (numOpponents > 21 ? 21 : numOpponents);
            effLaps = 99;
            useGridHook = (effOpps > 0);
            break;
        default:
            gameMode = kGameModeSandbox;
            effOpps = 0;
            effLaps = 99;
            break;
    }

    const int totalGrid = effOpps + 1;
    const int effGridPos = useGridHook
                               ? ((startingGridPos <= 0 || startingGridPos > totalGrid)
                                      ? totalGrid
                                      : startingGridPos)
                               : 1;
    const bool isMultiCarEvent = (effOpps > 0);

    using SetTrackFn = bool (*)(uintptr_t, int);
    using RacerClearFn = void (*)(uintptr_t);
    using RacerSetupFn = void (*)(uintptr_t, int, void*, void*);
    using GetTierObjFn = uintptr_t (*)(uintptr_t);
    using GetTierClassFn = int32_t (*)(uintptr_t);
    using PopulateOppsFn = void (*)(uintptr_t, int32_t, int32_t, int32_t, float);
    using GetCurCarFn = uintptr_t (*)(uintptr_t);
    using GetCarDescFn = uintptr_t (*)(uintptr_t);
    using CarCustomInitFn = void (*)(uintptr_t, int32_t);
    using StrAssignFn = void (*)(uintptr_t, uintptr_t);
    using CopyVecFn = void (*)(uintptr_t, uintptr_t, uintptr_t);
    using CreateLoadingFn = void (*)(uintptr_t, int32_t);
    using PopupMgrGetFn = uintptr_t (*)();
    using PopupMgrVoidFn = void (*)(uintptr_t);
    using SwitchSceneFn = void (*)(uintptr_t, int);

    auto setTrack = reinterpret_cast<SetTrackFn>(bias + kTrackMgrSetCurrentTrackVa);
    auto racerClear = reinterpret_cast<RacerClearFn>(bias + kRacerMgrClearVa);
    auto racerSetup = reinterpret_cast<RacerSetupFn>(bias + kRacerMgrSetupGridVa);
    auto getTierObj = reinterpret_cast<GetTierObjFn>(bias + kGlobalGetTierObjVa);
    auto getTierClass = reinterpret_cast<GetTierClassFn>(bias + kTierObjGetClassIdVa);
    auto populateOpps = reinterpret_cast<PopulateOppsFn>(bias + kRacerMgrPopulateOpponentsVa);
    auto getCurCar = reinterpret_cast<GetCurCarFn>(bias + kCarMarketGetCurrentCarVa);
    auto getCarDesc = reinterpret_cast<GetCarDescFn>(bias + kGetCarDescVa);
    auto carCustomInit = reinterpret_cast<CarCustomInitFn>(bias + kCarCustomInitDefaultVa);
    auto strAssign = reinterpret_cast<StrAssignFn>(bias + kStdStringAssignVa);
    auto copyVec = reinterpret_cast<CopyVecFn>(bias + kCopyCarVecVa);
    auto createLoading = reinterpret_cast<CreateLoadingFn>(bias + kCreateLoadingScreenVa);
    auto popupMgrGet = reinterpret_cast<PopupMgrGetFn>(bias + kPopupManagerGetVa);
    auto popupDismissAll = reinterpret_cast<PopupMgrVoidFn>(bias + kPopupManagerDismissAllVa);
    auto popupDismissActive = reinterpret_cast<PopupMgrVoidFn>(bias + kPopupManagerDismissActiveVa);
    auto screenHide = reinterpret_cast<PopupMgrVoidFn>(bias + kScreenHideVa);
    auto switchScene = reinterpret_cast<SwitchSceneFn>(bias + kSwitchSceneVa);

    if (useGridHook) {
        ensureCustomGridHookInstalled(bias, frame);
        g_gridApplyHits.store(0, std::memory_order_relaxed);
        g_gridPlaceHits.store(0, std::memory_order_relaxed);
        g_gridLastAppliedSlot.store(0, std::memory_order_relaxed);
        g_gridLastPlacedSlot.store(0, std::memory_order_relaxed);
        g_gridLastTotalCars.store(0, std::memory_order_relaxed);
        g_gridHookLogged = false;
        g_customGridPosOverride.store(effGridPos, std::memory_order_release);
    } else {
        g_customGridPosOverride.store(0, std::memory_order_release);
    }

    // Apply live Drafting / Slipstreaming Tweakables for this custom event
    applyDraftingTweakables(bias, draftingEnabled, false, frame);

    const uintptr_t lockedCarDesc = g_pendingLockedCarDesc.exchange(0, std::memory_order_acq_rel);
    const bool forceStockTrack = g_pendingForceStockTrack.exchange(false, std::memory_order_acq_rel);
    const int rawGameModeOverride = g_pendingRawGameMode.exchange(-1, std::memory_order_acq_rel);
    if (rawGameModeOverride >= 0) {
        gameMode = rawGameModeOverride;
        if (laps >= 1 && laps <= 99) effLaps = laps;
        if (numOpponents >= 0 && numOpponents <= 21) effOpps = numOpponents;
    }

    const InstalledModInfo* activeCarMod = modManagerActiveCar();
    const InstalledModInfo* activeTrackMod = modManagerActiveTrack();
    const bool useTrackModOverlay =
        (!forceStockTrack && activeTrackMod != nullptr && activeTrackMod->donorTrackId == trackId);

    // Scope AC track VFS overlay strictly to this custom race launch so RR3's
    // Brands Hatch Garage/Showroom stage and normal Career pre-race intros stay
    // 100% stock. Cache CGlobal so modManagerTryResolveOverlay() can auto-disarm
    // the very microsecond switchScene(G, 3) exits the race back to MainMenu.
    modManagerSetGuestGlobal(G);
    modManagerSetTrackOverlayArmed(useTrackModOverlay);
    modManagerSetTrackOverlayLaunching(useTrackModOverlay);

    bool launched = false;
    const char* carSrcTag = "cur";
    char matchedCarFolder[96]{};
    int oppUniqueCars = 0;
    uintptr_t resolvedCarDesc = 0;
    {
        GuestTlsScope tls;
        if (!setTrack(tm, trackId)) {
            modManagerSetTrackOverlayLaunching(false);
            modManagerSetTrackOverlayArmed(false);
            g_customGridPosOverride.store(0, std::memory_order_release);
            applyDraftingTweakables(bias, false, true, frame);
            appendGuestBootLine(kTimeTrialLogPath, "timetrial-launch-fail", frame, 0,
                                "reason=set_track_failed");
            return false;
        }

        const uintptr_t cm = G + kGlobalCarMarketOff;
        uintptr_t car = 0;
        uintptr_t carDesc = 0;
        if (lockedCarDesc != 0 && isReadableRange(lockedCarDesc, 16)) {
            // Instant Restart: preserve the EXACT car already driving!
            carDesc = lockedCarDesc;
            car = findOwnedCarInstanceByDesc(cm, bias, lockedCarDesc);
            readCarDescFolderName(carDesc, matchedCarFolder, sizeof(matchedCarFolder));
            carSrcTag = (car != 0) ? "locked_owned" : "locked_desc";
        } else if (autoPickModCar && activeCarMod != nullptr && activeCarMod->donor[0] != '\0') {
            car = findOwnedCarInstanceByDonor(cm, bias, activeCarMod->donor,
                                              matchedCarFolder, sizeof(matchedCarFolder));
            if (car != 0) {
                carDesc = getCarDesc(car);
                carSrcTag = "owned";
            } else {
                carDesc = findCarDescInDatabaseByDonor(bias, activeCarMod->donor,
                                                       matchedCarFolder, sizeof(matchedCarFolder));
                if (carDesc != 0) {
                    carSrcTag = "db";
                }
            }
        }
        if (carDesc == 0) {
            car = getCurCar(cm);
            if (car == 0 && isReadableRange(cm + 152, 16)) {
                const uintptr_t vb = *reinterpret_cast<const uintptr_t*>(cm + 152);
                const uintptr_t ve = *reinterpret_cast<const uintptr_t*>(cm + 160);
                if (vb != 0 && ve > vb && isReadableRange(vb, 8)) {
                    car = *reinterpret_cast<const uintptr_t*>(vb);
                }
            }
            if (car == 0 || !isReadableRange(car, 0xE0)) {
                modManagerSetTrackOverlayLaunching(false);
                modManagerSetTrackOverlayArmed(false);
                g_customGridPosOverride.store(0, std::memory_order_release);
                applyDraftingTweakables(bias, false, true, frame);
                appendGuestBootLine(kTimeTrialLogPath, "timetrial-launch-fail", frame, 0,
                                    "reason=no_car_instance");
                return false;
            }
            carDesc = getCarDesc(car);
            if (carDesc == 0 || !isReadableRange(carDesc, 16)) {
                modManagerSetTrackOverlayLaunching(false);
                modManagerSetTrackOverlayArmed(false);
                g_customGridPosOverride.store(0, std::memory_order_release);
                applyDraftingTweakables(bias, false, true, frame);
                appendGuestBootLine(kTimeTrialLogPath, "timetrial-launch-fail", frame, 0,
                                    "reason=null_car_desc");
                return false;
            }
            readCarDescFolderName(carDesc, matchedCarFolder, sizeof(matchedCarFolder));
            carSrcTag = "cur";
        }
        if (!isReadableRange(carDesc, 16)) {
            modManagerSetTrackOverlayLaunching(false);
            modManagerSetTrackOverlayArmed(false);
            g_customGridPosOverride.store(0, std::memory_order_release);
            applyDraftingTweakables(bias, false, true, frame);
            appendGuestBootLine(kTimeTrialLogPath, "timetrial-launch-fail", frame, 0,
                                "reason=unreadable_car_desc");
            return false;
        }
        resolvedCarDesc = carDesc;
        const int32_t playerCarId = *reinterpret_cast<const int32_t*>(carDesc);

        // Exact DebugRaceSelector (0x9f6118..0x9f61d4) + QuickRaceLauncher (0xa407f0) config block:
        auto* cfg = reinterpret_cast<uint8_t*>(G + kGlobalGameModeOff);
        *reinterpret_cast<int32_t*>(cfg + 0) = gameMode;
        *reinterpret_cast<int32_t*>(cfg + 8) = effLaps;
        *reinterpret_cast<uint64_t*>(cfg + 1832) = 0;
        *reinterpret_cast<int32_t*>(cfg + 1840) = 0;
        *reinterpret_cast<uint8_t*>(cfg + 1844) = 1;
        *reinterpret_cast<int32_t*>(cfg + 1848) = -1;
        *reinterpret_cast<uint8_t*>(cfg + 1852) = 0;
        *reinterpret_cast<uint64_t*>(cfg + 1856) = 0xFFFFFFFFFFFFFFFFULL;
        *reinterpret_cast<int32_t*>(cfg + 8400) = 0;

        *reinterpret_cast<uint64_t*>(G + kGlobalPreGridZeroOff) = 0;
        *reinterpret_cast<int32_t*>(G + kGlobalNumOpponentsOff) = effOpps;
        if (useGridHook) {
            *reinterpret_cast<int32_t*>(G + kGlobalPlayerGridPosOff) = effGridPos;
        }

        const uintptr_t rm = G + kGlobalRacerManagerOff;
        racerClear(rm);
        racerSetup(rm, effOpps, nullptr, nullptr);
        if (effOpps >= 1) {
            const uintptr_t tierObj = getTierObj(G + kGlobalTierParentOff);
            int32_t tierClass = 0;
            if (tierObj != 0 && isReadableRange(tierObj, 0x20)) {
                tierClass = getTierClass(tierObj);
            }
            populateOpps(rm, -1, tierClass, 1, 0.0f);
            if (opponentPreset > 0) {
                applyCustomOpponentRoster(rm, bias, playerCarId, opponentPreset,
                                          opponentIdsCsv, &oppUniqueCars);
            }
        }

        // QuickRaceLauncher (0xa40884) flag
        *reinterpret_cast<int32_t*>(G + kGlobalQuickLaunchFlagOff) = 1;

        // Player car selection + customisation block (G + 0x10BB0 / 0x10BB8):
        *reinterpret_cast<uintptr_t*>(G + kGlobalSelectedCarDescOff) = carDesc;
        auto* dst = reinterpret_cast<uint8_t*>(G + kGlobalSelectedCarCfgOff);
        if (car != 0 && isReadableRange(car, 0xE0)) {
            *reinterpret_cast<int32_t*>(dst + 0) = *reinterpret_cast<const int32_t*>(car + 72);
            strAssign(reinterpret_cast<uintptr_t>(dst + 0x08), car + 0x50);
            strAssign(reinterpret_cast<uintptr_t>(dst + 0x20), car + 0x68);
            std::memcpy(dst + 56, reinterpret_cast<const void*>(car + 128), 48);
            *reinterpret_cast<int32_t*>(dst + 104) = *reinterpret_cast<const int32_t*>(car + 176);
            if (reinterpret_cast<uintptr_t>(dst) != car + 72) {
                const uintptr_t v0 = *reinterpret_cast<const uintptr_t*>(car + 184);
                const uintptr_t v1 = *reinterpret_cast<const uintptr_t*>(car + 192);
                copyVec(G + kGlobalSelectedCarVecOff, v0, v1);
            }
            *reinterpret_cast<uint8_t*>(dst + 136) = *reinterpret_cast<const uint8_t*>(car + 208);
        } else {
            // Unowned CarDesc from global CarDatabase: cleanly reset strings & vector,
            // then run RR3's own default CarCustomisation initializer (0xC9C4FC).
            alignas(8) uint8_t emptySso[24]{};
            strAssign(reinterpret_cast<uintptr_t>(dst + 0x08),
                      reinterpret_cast<uintptr_t>(emptySso));
            strAssign(reinterpret_cast<uintptr_t>(dst + 0x20),
                      reinterpret_cast<uintptr_t>(emptySso));
            copyVec(G + kGlobalSelectedCarVecOff, 0, 0);
            carCustomInit(reinterpret_cast<uintptr_t>(dst), playerCarId);
        }

        // Dismiss any active Main Menu modal popups (e.g. Daily Login Reward) so they
        // never persist over the live race viewport or trigger RaceLoading auto-pause.
        const uintptr_t pm = popupMgrGet();
        if (pm != 0 && isWritableRange(pm, 0x150)) {
            popupDismissAll(pm);
            popupDismissActive(pm);
            const uintptr_t activePop = *reinterpret_cast<const uintptr_t*>(pm + 320);
            if (activePop != 0 && isReadableRange(activePop, 0x220)) {
                screenHide(activePop);
            }
            *reinterpret_cast<uintptr_t*>(pm + 320) = 0;
        }

        // Also dismiss any active RookieChampionship tutorial spotlight overlay
        // (black dim mask + pointing hands) and CALLOUT_F1_GROUP card so they
        // can never stay frozen over a launched Custom Race / Time Trial viewport.
        dismissGuestTutorialSpotlight("custom-race-launch");

        // Create native Track LoadingScreen (0xB0DB58) just like QuickRaceLauncher (0xA40960)
        // when no live loading screen is allocated (clear stale unmapped pointers defensively).
        const uintptr_t curLoading = *reinterpret_cast<const uintptr_t*>(G + kGlobalLoadingScreenOff);
        if (curLoading == 0 || !isReadableRange(curLoading, 0x40)) {
            if (curLoading != 0) {
                *reinterpret_cast<uintptr_t*>(G + kGlobalLoadingScreenOff) = 0;
            }
            createLoading(G, gameMode);
        }

        // Launch directly into Race scene (1)!
        // Keep trackOverlayLaunching armed until sceneState==1 is reached in telemetry.
        switchScene(G, 1);
        launched = true;
    }

    if (launched) {
        // Ensure stock track catalog is populated BEFORE resolving the banner track label
        // (prevents auto-launched Daytona/etc. Cup races from falling back to "Time Trial"!).
        if (timeTrialTrackCount() == 0) {
            timeTrialRefreshTrackCatalog();
        }
        char recKey[128]{};
        buildRecordKey(trackId, recKey, sizeof(recKey));
        findRecordByKey(recKey, &g_activeRecord);

        // Read RR3's live bKilometerUnits (G + 0x10CE1) cleanly outside mutex.
        bool kmhUnits = true;
        if (isReadableRange(G + kGlobalKilometerUnitsOff, 1)) {
            kmhUnits = (*reinterpret_cast<const uint8_t*>(G + kGlobalKilometerUnitsOff) != 0);
        }

        // Resolve track & car display names BEFORE acquiring g_ttMutex (never nest g_modMutex!).
        const platform::OverlayLanguage hudLang =
            platform::effectiveOverlayLanguage(switchPlatformSettings());
        const int hudLangIdx = static_cast<int>(hudLang);
        char resolvedTrackLbl[96]{};
        if (activeTrackMod != nullptr && activeTrackMod->donorTrackId == trackId) {
            std::snprintf(resolvedTrackLbl, sizeof(resolvedTrackLbl), "%s",
                          localizedModTrackName(activeTrackMod->id, activeTrackMod->name, hudLangIdx));
        } else {
            const int ti = timeTrialFindTrackIndex(trackId);
            if (ti >= 0) {
                char locT[112]{};
                formatLocalizedStockTrackName(g_tracks[ti].rawVenue, g_tracks[ti].rawVariant,
                                              g_tracks[ti].name, hudLangIdx, locT, sizeof(locT));
                std::snprintf(resolvedTrackLbl, sizeof(resolvedTrackLbl), "%s", locT);
            } else {
                const char* cn = lookupCuratedTrackName(trackId);
                if (cn != nullptr) {
                    char locT[112]{};
                    formatLocalizedStockTrackName("", "", cn, hudLangIdx, locT, sizeof(locT));
                    std::snprintf(resolvedTrackLbl, sizeof(resolvedTrackLbl), "%s", locT);
                } else {
                    std::snprintf(resolvedTrackLbl, sizeof(resolvedTrackLbl),
                                  ttLoc4(hudLang, "赛道 #%d", "賽道 #%d", "Track #%d", "コース #%d"),
                                  trackId);
                }
            }
        }
        char resolvedCarLbl[96]{};
        if (activeCarMod != nullptr) {
            std::snprintf(resolvedCarLbl, sizeof(resolvedCarLbl), "%s",
                          localizedModCarName(activeCarMod->id, activeCarMod->name, hudLangIdx));
        } else {
            std::snprintf(resolvedCarLbl, sizeof(resolvedCarLbl), "%s",
                          ttLoc4(hudLang, "原版车库车辆", "原版車庫車輛", "Current Car", "標準車両"));
        }

        mutexLock(&g_ttMutex);
        g_lastLaunch.valid = true;
        g_lastLaunch.trackId = trackId;
        g_lastLaunch.raceMode = mode;
        g_lastLaunch.laps = effLaps;
        g_lastLaunch.numOpponents = effOpps;
        g_lastLaunch.startingGridPos = effGridPos;
        g_lastLaunch.draftingEnabled = draftingEnabled;
        g_lastLaunch.opponentPreset = opponentPreset;
        std::snprintf(g_lastLaunch.opponentIds, sizeof(g_lastLaunch.opponentIds), "%s",
                      (opponentIdsCsv != nullptr && opponentIdsCsv[0] != '\0') ? opponentIdsCsv : "609,155,156,6,2");
        g_lastLaunch.carDescPtr = resolvedCarDesc;
        g_lastLaunch.useTrackModOverlay = useTrackModOverlay;

        g_live = TimeTrialLiveState{};
        g_live.sessionActive = true;
        g_live.inRaceScene = true;
        g_live.trackId = trackId;
        g_live.raceMode = mode;
        g_live.continuousHotlap = continuousHotlap;
        g_live.isCustomCup = isMultiCarEvent;
        g_live.draftingEnabled = draftingEnabled;
        g_live.totalLaps = effLaps;
        g_live.numOpponents = effOpps;
        g_live.startingGridPos = effGridPos;
        g_live.liveRacePos = 0;
        g_live.useKilometerUnits = kmhUnits;
        g_live.lapNumber = 1;
        g_live.lapValid = true;
        g_live.bestLapSec = g_activeRecord.valid ? g_activeRecord.bestLapSec : 0.0;
        g_live.bestS1Sec = g_activeRecord.valid ? g_activeRecord.bestS1Sec : 0.0;
        g_live.bestS2Sec = g_activeRecord.valid ? g_activeRecord.bestS2Sec : 0.0;
        g_live.bestS3Sec = g_activeRecord.valid ? g_activeRecord.bestS3Sec : 0.0;
        std::snprintf(g_live.trackLabel, sizeof(g_live.trackLabel), "%s", resolvedTrackLbl);
        std::snprintf(g_live.carLabel, sizeof(g_live.carLabel), "%s", resolvedCarLbl);
        if (isMultiCarEvent) {
            std::snprintf(g_live.lastEventMsg, sizeof(g_live.lastEventMsg),
                          ttLoc4(hudLang,
                                 "%s  第%d/%d位  %d圈%s",
                                 "%s  第%d/%d位  %d圈%s",
                                 "%s  P%d/%d  %dL%s",
                                 "%s  P%d/%d  %d周%s"),
                          customRaceModeShortTag(mode),
                          effGridPos, totalGrid, effLaps,
                          draftingEnabled ? ttLoc4(hudLang, " 尾流", " 尾流", " DRAFT", " スリップ") : "");
        } else if (!isSoloTtMode) {
            std::snprintf(g_live.lastEventMsg, sizeof(g_live.lastEventMsg),
                          ttLoc4(hudLang, "%s 就绪%s", "%s 就緒%s", "%s READY%s", "%s 準備完了%s"),
                          customRaceModeShortTag(mode),
                          draftingEnabled ? ttLoc4(hudLang, " (尾流)", " (尾流)", " (DRAFT)", " (スリップ)") : "");
        } else {
            std::snprintf(g_live.lastEventMsg, sizeof(g_live.lastEventMsg), "%s",
                          ttLoc4(hudLang, "单人计时赛就绪", "單人計時賽就緒",
                                 "SOLO TIME TRIAL READY", "ソロタイムアタック準備完了"));
        }
        g_live.lastEventFrames = 180;
        mutexUnlock(&g_ttMutex);

        // Reset lap tracker
        g_hasPrevCarPos = false;
        g_hasPrevLapU = false;
        g_splineSignLocked = false;
        g_lapStartTick = 0;
        g_sectorStartSec = 0.0;
        g_currentSector = 0;
        g_lastBinRecorded = -1;
        g_offTrackFrames = 0;
        std::memset(g_curLapBins, 0, sizeof(g_curLapBins));
        std::memset(g_curLapBinFilled, 0, sizeof(g_curLapBinFilled));

        char diag[340];
        std::snprintf(diag, sizeof(diag),
                      "track_id=%d mode=%s(gm=%d) laps=%d opps=%d grid=P%d/%d draft=%d opp_preset=%d(%d) track=%s car=%s car_src=%s car_folder=%s pb=%.3f",
                      trackId, customRaceModeShortTag(mode), gameMode,
                      effLaps, effOpps, effGridPos, totalGrid,
                      draftingEnabled ? 1 : 0, opponentPreset, oppUniqueCars,
                      g_live.trackLabel, g_live.carLabel, carSrcTag,
                      matchedCarFolder[0] != '\0' ? matchedCarFolder : "unknown",
                      g_live.bestLapSec);
        appendGuestBootLine(kTimeTrialLogPath, "timetrial-launched", frame, 0, diag);
        flushGuestBootLog(kTimeTrialLogPath);
    }
    return launched;
}

void restoreCarDescDriftLocked();
void restoreGearboxLocked();
void resetAcPhysicsStateLocked();

void executeReturnToMenu(unsigned long long frame) {
    // Disarm AC track mod overlay AND restore persistent CarDesc drift + Gearbox
    // fields BEFORE switchScene(G, 3) tears down GameScene & loads Brands Hatch!
    modManagerSetTrackOverlayLaunching(false);
    modManagerSetTrackOverlayArmed(false);
    restoreCarDescDriftLocked();
    restoreGearboxLocked();
    resetAcPhysicsStateLocked();
    if (!loaderMainImageMapped()) return;
    const uintptr_t bias = resolveMainImageLoadBias();
    const uintptr_t G = raceStateResolveGlobal();
    if (bias == 0 || G == 0 || !isWritableRange(G, 512)) return;
    applyDraftingTweakables(bias, false, true, frame);
    if (isWritableRange(G + kGlobalQuickLaunchFlagOff, 4)) {
        *reinterpret_cast<int32_t*>(G + kGlobalQuickLaunchFlagOff) = 0;
    }
    using PopupMgrGetFn = uintptr_t (*)();
    using PopupMgrVoidFn = void (*)(uintptr_t);
    using SwitchSceneFn = void (*)(uintptr_t, int);
    auto popupMgrGet = reinterpret_cast<PopupMgrGetFn>(bias + kPopupManagerGetVa);
    auto popupDismissAll = reinterpret_cast<PopupMgrVoidFn>(bias + kPopupManagerDismissAllVa);
    auto popupDismissActive = reinterpret_cast<PopupMgrVoidFn>(bias + kPopupManagerDismissActiveVa);
    auto switchScene = reinterpret_cast<SwitchSceneFn>(bias + kSwitchSceneVa);
    {
        GuestTlsScope tls;
        const uintptr_t pm = popupMgrGet();
        if (pm != 0 && isWritableRange(pm, 0x150)) {
            popupDismissAll(pm);
            popupDismissActive(pm);
        }
        switchScene(G, 3);
    }
    g_customGridPosOverride.store(0, std::memory_order_release);
    mutexLock(&g_ttMutex);
    g_live.sessionActive = false;
    g_live.inRaceScene = false;
    g_live.isCustomCup = false;
    g_live.liveRacePos = 0;
    mutexUnlock(&g_ttMutex);
    appendGuestBootLine(kTimeTrialLogPath, "timetrial-return-menu", frame, 0, "scene=3");
    flushGuestBootLog(kTimeTrialLogPath);
}

// ---------------------------------------------------------------------------
// Spline Projection & 60 Hz Precision Lap / Sector / Ghost Delta Engine
// ---------------------------------------------------------------------------

void syncSplineCache() {
    const uint32_t gen = splineGeneration();
    if (gen == g_cachedSplineGen && !g_splineLoop.empty()) return;
    const SplineFile* sf = splineLastOpened();
    if (sf == nullptr) return;
    const SplineChunk* ch = sf->chunk("centre_spline");
    if (ch == nullptr || ch->nodes.size() < 4) {
        ch = sf->chunk("start_spline");
    }
    if (ch == nullptr || ch->nodes.size() < 4) return;

    g_splineLoop.clear();
    g_splineLoop.reserve(ch->nodes.size());
    double cum = 0.0;
    for (size_t i = 0; i < ch->nodes.size(); ++i) {
        const double x = static_cast<double>(ch->nodes[i].x) / 16.0;
        const double y = static_cast<double>(ch->nodes[i].y) / 16.0;
        if (i > 0) {
            const double dx = x - g_splineLoop[i - 1].x;
            const double dy = y - g_splineLoop[i - 1].y;
            cum += std::sqrt(dx * dx + dy * dy);
        }
        g_splineLoop.push_back(SplinePt2D{x, y, cum});
    }
    if (!g_splineLoop.empty()) {
        const double dx = g_splineLoop.front().x - g_splineLoop.back().x;
        const double dy = g_splineLoop.front().y - g_splineLoop.back().y;
        g_splineTotalLenM = cum + std::sqrt(dx * dx + dy * dy);
    }
    g_cachedSplineGen = gen;
    g_splineSignLocked = false;
}

double projectOntoSpline(double px, double py, float* outU, float* outDistM) {
    const size_t n = g_splineLoop.size();
    if (n < 3 || g_splineTotalLenM < 10.0) {
        *outU = 0.0f;
        *outDistM = 0.0f;
        return 1e9;
    }
    double bestD2 = 1e18;
    double bestArc = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const SplinePt2D& a = g_splineLoop[i];
        const SplinePt2D& b = g_splineLoop[(i + 1) % n];
        const double dx = b.x - a.x;
        const double dy = b.y - a.y;
        const double len2 = dx * dx + dy * dy;
        double t = 0.0;
        if (len2 > 1e-6) {
            t = ((px - a.x) * dx + (py - a.y) * dy) / len2;
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
        }
        const double qx = a.x + t * dx;
        const double qy = a.y + t * dy;
        const double d2 = (px - qx) * (px - qx) + (py - qy) * (py - qy);
        if (d2 < bestD2) {
            bestD2 = d2;
            const double segLen = std::sqrt(len2);
            bestArc = a.cumM + t * segLen;
        }
    }
    double u = bestArc / g_splineTotalLenM;
    while (u < 0.0) u += 1.0;
    while (u >= 1.0) u -= 1.0;
    *outU = static_cast<float>(u);
    *outDistM = static_cast<float>(std::sqrt(bestD2));
    return bestD2;
}

// Live per-car AC physics bridge (verified CarPerformance offsets in libRealRacing3.so:
//   CAR + 0x2d8 == CAR + 0x298 -> CarPerformance*
//   CarPerformance + 0x4a8     -> CarDesc* (owner cross-check)
//   CarPerformance + 0x4c4     -> float TopSpeed (mph, read every tick at 0xc2a8b4 / 0xc289d8)
//   CarPerformance + 0x4c8     -> float Acceleration (0-60 mph s, smaller=faster, read at 0xc2aa0c)
//   CarPerformance + 0x4cc     -> float StoppingPower (60-0 ft, smaller=stronger, read at 0x12f9b4c)
//   CarPerformance + 0x4d0     -> float Grip (lateral G, larger=more grip, read at 0x12f4d44))
constexpr uintptr_t kCarPerfModPtrOff = 0x298ULL;
constexpr uintptr_t kCarPerfPtrOff = 0x2D8ULL;
constexpr uintptr_t kCarPerfDescPtrOff = 0x4A8ULL;
constexpr uintptr_t kCarPerfTopSpeedOff = 0x4C4ULL;
constexpr uintptr_t kCarPerfAccelOff = 0x4C8ULL;
constexpr uintptr_t kCarPerfBrakeOff = 0x4CCULL;
constexpr uintptr_t kCarPerfGripOff = 0x4D0ULL;
// Verified live FMC surface flags on CarPhysicsBody (Car + 0x288):
//   0x15872b0..0x1587308 reads 4 x int16_t wheel FMC flags at phys + 0xCB0 (stride 0x40)
//   and writes aggregate OR bitmask (uint32_t) to phys + 0xEB4 (#3764).
//   Car::getSurfaceType (0xc2d844..0xc2d884) decodes bits:
//     0x0800 = Kerb/Rumble, 0x4000 = Road/Tarmac, 0x2000 = Dirt/Sand,
//     0x1000 = Gravel (FMC_FLAG_GRAVEL 0x1002), 0x8000 = Grass (FMC_FLAG_GRASS 0x8002).
constexpr uintptr_t kPhysWheelSurfBaseOff = 0xCB0ULL;
constexpr uintptr_t kPhysWheelSurfStride = 0x40ULL;
constexpr uintptr_t kPhysAggSurfaceMaskOff = 0xEB4ULL;
constexpr uint32_t kFmcBitKerb = 0x0800u;
constexpr uint32_t kFmcBitGravel = 0x1000u;
constexpr uint32_t kFmcBitDirt = 0x2000u;
constexpr uint32_t kFmcBitRoad = 0x4000u;
constexpr uint32_t kFmcBitGrass = 0x8000u;
// Verified CarDesc drift / oversteer / understeer fields from CarPerformance vtable
// (0x1ecb060: vtable[+0x38..+0x68] at 0x12f4e4c..0x12f4e9c load CarDesc* = *(perf + 0x4A8),
// then read floats at carDesc + 0x5F8..0x610! NEVER write perf + 0x538..0x550 — those are
// std::vector heap pointers freed inside ~CarPerformance() at 0x12fd518..0x12fd558!).
constexpr uintptr_t kCarDescUsMinSpdOff = 0x5F8ULL;
constexpr uintptr_t kCarDescUsMaxSpdOff = 0x5FCULL;
constexpr uintptr_t kCarDescUsMinFacOff = 0x600ULL;
constexpr uintptr_t kCarDescUsMaxFacOff = 0x604ULL;
constexpr uintptr_t kCarDescOversteerOff = 0x608ULL;
constexpr uintptr_t kCarDescOversteerBrkOff = 0x60CULL;
constexpr uintptr_t kCarDescSideForceOff = 0x610ULL;

// Verified live Gearbox offsets in libRealRacing3.so (0x15a5094 / 0x15a4e14 / 0x10b34ec):
//   CAR + 0x450                -> Gearbox* (shared by driving physics 0xc2ab30 & FMOD engine audio 0x1011828)
//   Gearbox + 0x20 (#32)       -> CarDesc* (owner cross-check == perf->carDesc)
//   Gearbox + 0x28 (#40)       -> int32_t numGears (numGears==1 natively locks Gear 0 at 0x15a4e5c!)
//   Gearbox + 0x2C (#44)       -> int32_t currentGear (0-based: 0=1st, 1=2nd, ..., -1=Neutral/Reverse)
//   Gearbox + 0x38 (#56)       -> float* gearTopSpeedFractions (heap array[origNumGears]; edit in-place ONLY)
//   Gearbox + 0x54 (#84)       -> int32_t pendingGear
//   Gearbox + 0x7C (#124)      -> float currentRpm
//   Gearbox + 0x9C (#156)      -> float downshiftRpm
//   Gearbox + 0xA4 (#164)      -> float redlineRpm
//   Gearbox + 0xB0 (#176)      -> float maxSpeed (topSpeedMph * 117.0f at 0x10b34ec)
//   Gearbox + 0x2A0 (#672)     -> int32_t gearSelectionMode (0=AUTO, 1=MANUAL_REVERSE, 2=MANUAL; 0x15a4454 / 0xc2944c)
//   CAR + 0x80C (#2060)        -> uint8_t reversing flag (0xc29470 / 0xc29690)
constexpr uintptr_t kCarGearboxPtrOff = 0x450ULL;
constexpr uintptr_t kCarReversingOff = 0x80CULL;
constexpr uintptr_t kGbCarDescPtrOff = 0x20ULL;
constexpr uintptr_t kGbNumGearsOff = 0x28ULL;
constexpr uintptr_t kGbCurGearOff = 0x2CULL;
constexpr uintptr_t kGbFracsPtrOff = 0x38ULL;
constexpr uintptr_t kGbGearDataTableOff = 0x48ULL;
constexpr uintptr_t kGbPendingGearOff = 0x54ULL;
constexpr uintptr_t kGbCurRpmOff = 0x7CULL;
constexpr uintptr_t kGbDownshiftRpmOff = 0x9CULL;
constexpr uintptr_t kGbRedlineRpmOff = 0xA4ULL;
constexpr uintptr_t kGbMaxSpeedOff = 0xB0ULL;
constexpr uintptr_t kGbGearSelectModeOff = 0x2A0ULL;

struct AcCarPhysicsState {
    uintptr_t perfPtr{0};
    uintptr_t carDescPtr{0};
    char modId[64]{};
    float origTopMph{0.0f};
    float origAccelS{0.0f};
    float origBrakeFt{0.0f};
    float origGripG{0.0f};
    float origUsMinSpd{0.0f};
    float origUsMaxSpd{0.0f};
    float origUsMinFac{1.0f};
    float origUsMaxFac{1.0f};
    float origOversteer{-1.0f};
    float origOversteerBrk{-1.0f};
    float origSideForce{-1.0f};
    bool hasDriftSnapshot{false};
    bool driftWritten{false};
    float appliedTopMph{0.0f};
    float appliedAccelS{0.0f};
    float appliedBrakeFt{0.0f};
    float appliedGripG{0.0f};
    float appliedUsMinFac{1.0f};
    float appliedUsMaxFac{1.0f};
    float appliedOversteer{-1.0f};
    float appliedOversteerBrk{-1.0f};
    float appliedSideForce{-1.0f};
    int appliedDriftMode{-1};
    int appliedWeatherEff{-1};
    int appliedSurfaceType{-1};
    int appliedSurfBucket{-1};
    uint64_t lastSurfaceWriteTick{0};
    bool appliedAc{false};
    bool applied{false};

    // In-place Gearbox snapshot & target state (never swaps heap pointers).
    uintptr_t gbPtr{0};
    uintptr_t gbFracsPtr{0};
    uintptr_t origGearDataTable{0};
    bool gearDataTableNulled{false};
    int origNumGears{0};
    float origGearFracs[10]{};
    float origDownshiftRpm{0.0f};
    float origGbMaxSpeed{0.0f};
    int appliedNumGears{0};
    float appliedGearFracs[10]{};
    float appliedDownshiftRpm{0.0f};
    float appliedGbMaxSpeed{0.0f};
    bool gbApplied{false};
};
AcCarPhysicsState g_acPhys{};

void restoreCarDescDriftLocked() {
    if (!g_acPhys.hasDriftSnapshot || !g_acPhys.driftWritten || g_acPhys.carDescPtr == 0) {
        return;
    }
    if (isWritableRange(g_acPhys.carDescPtr + kCarDescUsMinSpdOff, 0x1C)) {
        const float curMinSpd = *reinterpret_cast<const float*>(g_acPhys.carDescPtr + kCarDescUsMinSpdOff);
        const float curMaxSpd = *reinterpret_cast<const float*>(g_acPhys.carDescPtr + kCarDescUsMaxSpdOff);
        if (std::fabs(curMinSpd - g_acPhys.origUsMinSpd) < 0.01f &&
            std::fabs(curMaxSpd - g_acPhys.origUsMaxSpd) < 0.01f) {
            *reinterpret_cast<float*>(g_acPhys.carDescPtr + kCarDescUsMinFacOff) = g_acPhys.origUsMinFac;
            *reinterpret_cast<float*>(g_acPhys.carDescPtr + kCarDescUsMaxFacOff) = g_acPhys.origUsMaxFac;
            *reinterpret_cast<float*>(g_acPhys.carDescPtr + kCarDescOversteerOff) = g_acPhys.origOversteer;
            *reinterpret_cast<float*>(g_acPhys.carDescPtr + kCarDescOversteerBrkOff) = g_acPhys.origOversteerBrk;
            *reinterpret_cast<float*>(g_acPhys.carDescPtr + kCarDescSideForceOff) = g_acPhys.origSideForce;
        }
    }
    g_acPhys.driftWritten = false;
}

void resetAcPhysicsStateLocked() {
    g_acPhys = AcCarPhysicsState{};
    g_raceSessionGen.fetch_add(1, std::memory_order_relaxed);
}

void restoreGearboxLocked() {
    if (!g_acPhys.gbApplied || g_acPhys.gbPtr == 0 || g_acPhys.origNumGears < 1) {
        return;
    }
    if (isWritableRange(g_acPhys.gbPtr, 0xC0) &&
        *reinterpret_cast<const uintptr_t*>(g_acPhys.gbPtr + kGbCarDescPtrOff) == g_acPhys.carDescPtr) {
        *reinterpret_cast<int32_t*>(g_acPhys.gbPtr + kGbNumGearsOff) = g_acPhys.origNumGears;
        *reinterpret_cast<float*>(g_acPhys.gbPtr + kGbDownshiftRpmOff) = g_acPhys.origDownshiftRpm;
        *reinterpret_cast<float*>(g_acPhys.gbPtr + kGbMaxSpeedOff) = g_acPhys.origGbMaxSpeed;
        if (g_acPhys.gearDataTableNulled) {
            *reinterpret_cast<uintptr_t*>(g_acPhys.gbPtr + kGbGearDataTableOff) =
                g_acPhys.origGearDataTable;
        }
        const uintptr_t fracsPtr = *reinterpret_cast<const uintptr_t*>(g_acPhys.gbPtr + kGbFracsPtrOff);
        if (fracsPtr != 0 && fracsPtr == g_acPhys.gbFracsPtr &&
            isWritableRange(fracsPtr, static_cast<size_t>(g_acPhys.origNumGears) * sizeof(float))) {
            auto* fracs = reinterpret_cast<float*>(fracsPtr);
            for (int i = 0; i < g_acPhys.origNumGears; ++i) {
                fracs[i] = g_acPhys.origGearFracs[i];
            }
        }
    }
    g_acPhys.gearDataTableNulled = false;
    g_acPhys.gbApplied = false;
}

void syncActiveAcCarPhysics(unsigned long long frame) {
    // Always keep the lock-free NFS 2015 Chase Camera style atomic in sync with user settings!
    const platform::SwitchSettings& sw = switchPlatformSettings();
    g_chaseCamStyleAtomic.store(static_cast<int>(sw.chaseCamStyle), std::memory_order_relaxed);
    g_camDistPctAtomic.store(sw.nfsCamDistPct, std::memory_order_relaxed);
    g_camHeightPctAtomic.store(sw.nfsCamHeightPct, std::memory_order_relaxed);
    g_camFovOffAtomic.store(sw.nfsCamFovOffset, std::memory_order_relaxed);
    g_camSwingPctAtomic.store(sw.nfsCamDriftSwingPct, std::memory_order_relaxed);
    g_camRollPctAtomic.store(sw.nfsCamRollPct, std::memory_order_relaxed);
    g_cockpitSeatForeCmAtomic.store(sw.cockpitSeatForeCm, std::memory_order_relaxed);
    g_cockpitSeatHeightCmAtomic.store(sw.cockpitSeatHeightCm, std::memory_order_relaxed);
    g_cockpitFovOffAtomic.store(sw.cockpitFovOffset, std::memory_order_relaxed);
    g_cockpitLookApexPctAtomic.store(sw.cockpitLookApexPct, std::memory_order_relaxed);
    {
        const InstalledModInfo* camCar = modManagerActiveCar();
        int extraDistMilli = 0;
        int extraHeightMilli = 0;
        if (camCar != nullptr && camCar->chassisLengthM > 1.5f && camCar->chassisHeightM > 0.5f) {
            const float extraLenM = std::clamp(camCar->chassisLengthM - 4.75f, 0.0f, 9.0f);
            const float extraHtM = std::clamp(camCar->chassisHeightM - 1.55f, 0.0f, 2.5f);
            const float extraWidM = std::clamp(camCar->chassisWidthM - 2.30f, 0.0f, 2.0f);
            const float extraDistM = extraLenM * 0.85f + extraHtM * 1.45f + extraWidM * 0.45f;
            const float extraHeightM = extraHtM * 1.05f + extraLenM * 0.16f;
            if (extraDistM >= 0.85f || extraHeightM >= 0.45f) {
                extraDistMilli = static_cast<int>(extraDistM * 32000.0f);
                extraHeightMilli = static_cast<int>(extraHeightM * 32000.0f);
            }
        }
        g_camExtraDistMilliU.store(extraDistMilli, std::memory_order_relaxed);
        g_camExtraHeightMilliU.store(extraHeightMilli, std::memory_order_relaxed);
        const bool isLowRoofCar =
            (camCar != nullptr && camCar->chassisHeightM > 0.5f && camCar->chassisHeightM < 1.38f);
        g_cockpitLowRoofAtomic.store(isLowRoofCar ? 1 : 0, std::memory_order_relaxed);
    }
    const int wantDriftMode = static_cast<int>(sw.driftPhysicsMode);
    const int curWeatherEff = rr3::weatherEffectiveMode();
    const bool wantWeatherGrip = (curWeatherEff == 3 || curWeatherEff == 4 || curWeatherEff == 5);

    if (!loaderMainImageMapped()) return;
    const uintptr_t G = raceStateResolveGlobal();
    if (G == 0 || !isReadableRange(G + kGlobalSceneStateOff, 4)) return;
    const int32_t sceneState = *reinterpret_cast<const int32_t*>(G + kGlobalSceneStateOff);
    if (sceneState != 1) {
        // Left race scene: restore persistent CarDesc drift fields back to pristine stock
        // values and clear cached per-race CarPerformance & Gearbox pointers cleanly!
        if (g_acPhys.perfPtr != 0 || g_acPhys.driftWritten) {
            restoreCarDescDriftLocked();
            g_acPhys = AcCarPhysicsState{};
            g_raceSessionGen.fetch_add(1, std::memory_order_relaxed);
        }
        g_activeRaceCamView.store(-1, std::memory_order_relaxed);
        g_liveSurfaceTypeAtomic.store(0, std::memory_order_relaxed);
        next_shaders::setLiveSurfaceType(0);
        g_liveLooseFracMilli.store(0, std::memory_order_relaxed);
        g_liveOnKerbAtomic.store(0, std::memory_order_relaxed);
        g_liveFmcMaskAtomic.store(0u, std::memory_order_relaxed);
        g_liveWheelGravelCnt.store(0, std::memory_order_relaxed);
        g_liveWheelDirtCnt.store(0, std::memory_order_relaxed);
        g_liveWheelGrassCnt.store(0, std::memory_order_relaxed);
        g_liveWheelKerbCnt.store(0, std::memory_order_relaxed);
        g_liveWheelRoadCnt.store(0, std::memory_order_relaxed);
        mutexLock(&g_ttMutex);
        g_live.hasLiveGearbox = false;
        g_live.liveGear = 0;
        g_live.liveNumGears = 0;
        g_live.liveRpmFrac = 0.0f;
        g_live.liveReversing = false;
        g_live.liveRpm = 0.0f;
        g_live.liveShiftMode = 0;
        g_live.liveSurfaceType = 0;
        g_live.liveFmcMask = 0u;
        g_live.liveLooseWheelFrac = 0.0f;
        mutexUnlock(&g_ttMutex);
        return;
    }

    const RaceStateSample& rs = raceStateSample();
    uintptr_t carAddr = 0;
    if (rs.activeIndex >= 0 && rs.activeIndex < rs.metricsCount &&
        rs.metrics[rs.activeIndex].carAddress != 0) {
        carAddr = rs.metrics[rs.activeIndex].carAddress;
    } else {
        for (int i = 0; i < rs.metricsCount; ++i) {
            if (rs.metrics[i].valid && rs.metrics[i].carAddress != 0) {
                carAddr = rs.metrics[i].carAddress;
                break;
            }
        }
    }
    if (carAddr == 0 || !isReadableRange(carAddr + kCarPerfModPtrOff, 0x1D0)) {
        return;
    }

    const uintptr_t perfMod = *reinterpret_cast<const uintptr_t*>(carAddr + kCarPerfModPtrOff);
    const uintptr_t perf = *reinterpret_cast<const uintptr_t*>(carAddr + kCarPerfPtrOff);
    if (perf == 0 || perf != perfMod || !isWritableRange(perf + kCarPerfDescPtrOff, 0x30)) {
        return;
    }

    const uintptr_t carDesc = *reinterpret_cast<const uintptr_t*>(perf + kCarPerfDescPtrOff);
    if (carDesc == 0 || !isReadableRange(carDesc, 0x680)) {
        return;
    }

    auto clampF = [](float v, float lo, float hi) -> float {
        return v < lo ? lo : (v > hi ? hi : v);
    };

    // --- Live Gearbox Shift-Mode Sync & Telemetry for ALL cars (Stock + AC MOD) ---
    // Keeps Gearbox+0x2A0 (#672) synced to the user's Manual Transmission toggle (2=MANUAL, 0=AUTO)
    // so mid-race toggling works immediately and recovers if Car::updateManualShift (0xc294b0)
    // clears it on a transient controller-check frame.
    const uintptr_t liveGb = *reinterpret_cast<const uintptr_t*>(carAddr + kCarGearboxPtrOff);
    if (liveGb != 0 && isWritableRange(liveGb, 0x2B0) &&
        *reinterpret_cast<const uintptr_t*>(liveGb + kGbCarDescPtrOff) == carDesc) {
        auto* pShiftMode = reinterpret_cast<int32_t*>(liveGb + kGbGearSelectModeOff);
        const int32_t liveNgBefore = *reinterpret_cast<const int32_t*>(liveGb + kGbNumGearsOff);
        // 1-speed direct-drive EVs (numGears == 1) MUST stay in AUTO (0): ELF 0xc29588 +
        // 0x15a4d64 prove pressing Downshift in MANUAL (2) from gear 0 drops into Neutral (-1)
        // at ANY speed (zero drive torque at 300 km/h!).
        const int32_t wantMode = (sw.manualTransmission && liveNgBefore != 1) ? 2 : 0;
        const int32_t prevMode = *pShiftMode;
        if (prevMode != wantMode) {
            *pShiftMode = wantMode;
            static uintptr_t s_lastSyncGb = 0;
            static int32_t s_lastSyncWant = -1;
            static int s_syncLogCount = 0;
            if (s_lastSyncGb != liveGb || s_lastSyncWant != wantMode) {
                s_lastSyncGb = liveGb;
                s_lastSyncWant = wantMode;
                s_syncLogCount = 0;
            }
            if (s_syncLogCount < 8) {
                ++s_syncLogCount;
                const int32_t ngLog = *reinterpret_cast<const int32_t*>(liveGb + kGbNumGearsOff);
                char mdiag[160];
                std::snprintf(mdiag, sizeof(mdiag),
                              "gb=0x%llx prev=%d new=%d gears=%d",
                              static_cast<unsigned long long>(liveGb),
                              prevMode, wantMode, ngLog);
                appendGuestBootLine(kTimeTrialLogPath, "manual-gearbox-live-sync", frame,
                                    static_cast<unsigned long long>(wantMode), mdiag);
            }
        }
        const float curRpm = *reinterpret_cast<const float*>(liveGb + kGbCurRpmOff);
        const float redRpm = std::max(2000.0f, *reinterpret_cast<const float*>(liveGb + kGbRedlineRpmOff));
        const int32_t liveG = *reinterpret_cast<const int32_t*>(liveGb + kGbCurGearOff);
        const int32_t liveNg = *reinterpret_cast<const int32_t*>(liveGb + kGbNumGearsOff);
        const bool isRev = isReadableRange(carAddr + kCarReversingOff, 1) &&
                           (*reinterpret_cast<const uint8_t*>(carAddr + kCarReversingOff) != 0);
        mutexLock(&g_ttMutex);
        g_live.hasLiveGearbox = (liveNg >= 1 && liveNg <= 9);
        g_live.liveGear = liveG;
        g_live.liveNumGears = liveNg;
        g_live.liveRpm = curRpm;
        g_live.liveRpmFrac = clampF(curRpm / redRpm, 0.0f, 1.0f);
        g_live.liveReversing = isRev;
        g_live.liveShiftMode = *pShiftMode;
        mutexUnlock(&g_ttMutex);
    }

    const InstalledModInfo* activeCar = modManagerActiveCar();
    const bool wantAcPhysics =
        (activeCar != nullptr && (activeCar->hasPhysics || activeCar->gears > 0) &&
         activeCar->donor[0] != '\0' &&
         carDescMatchesDonor(carDesc, activeCar->donor, nullptr, 0));
    const int liveSurf = g_liveSurfaceTypeAtomic.load(std::memory_order_relaxed);
    const int wGravel = g_liveWheelGravelCnt.load(std::memory_order_relaxed);
    const int wDirt = g_liveWheelDirtCnt.load(std::memory_order_relaxed);
    const int wGrass = g_liveWheelGrassCnt.load(std::memory_order_relaxed);
    const int wKerb = g_liveWheelKerbCnt.load(std::memory_order_relaxed);
    const bool hasLooseSurface =
        (liveSurf != 0) || (wGravel > 0) || (wDirt > 0) || (wGrass > 0) || (wKerb > 0);
    const bool wantDrift = (wantDriftMode > 0) || wantWeatherGrip || hasLooseSurface;
    const bool canWriteDrift = isWritableRange(carDesc + kCarDescUsMinSpdOff, 0x1C);

    // Drivetrain & Rally class recognition (from car mod.json #126)
    bool isAwd = false;
    bool isRallyCar = false;
    if (activeCar != nullptr && wantAcPhysics) {
        if (activeCar->drivetrain[0] != '\0') {
            isAwd = (std::strcmp(activeCar->drivetrain, "AWD") == 0 ||
                     std::strcmp(activeCar->drivetrain, "4WD") == 0 ||
                     std::strcmp(activeCar->drivetrain, "awd") == 0);
        }
        isRallyCar = activeCar->isRally ||
                     (activeCar->rallyClass[0] != '\0' &&
                      std::strcmp(activeCar->rallyClass, "none") != 0);
        if (isRallyCar && activeCar->drivetrain[0] == '\0') {
            isAwd = true;
        }
    }
    const float liveSpeedKph =
        static_cast<float>(g_camSpeedMphMilli.load(std::memory_order_relaxed)) * 0.001f * kMphToKph;
    const int hydroBucket =
        (curWeatherEff >= 4 && liveSpeedKph > 145.0f)
            ? std::min(4, static_cast<int>((liveSpeedKph - 145.0f) / 25.0f) + 1)
            : 0;
    const int curSurfBucket =
        (liveSurf << 12) | (wGravel << 9) | (wDirt << 6) | (wGrass << 3) |
        (wKerb & 7) | (hydroBucket << 16);

    auto* pTop = reinterpret_cast<float*>(perf + kCarPerfTopSpeedOff);
    auto* pAccel = reinterpret_cast<float*>(perf + kCarPerfAccelOff);
    auto* pBrake = reinterpret_cast<float*>(perf + kCarPerfBrakeOff);
    auto* pGrip = reinterpret_cast<float*>(perf + kCarPerfGripOff);

    // Snapshot pristine donor/stock stats once per newly constructed CarPerformance instance.
    if (g_acPhys.perfPtr != perf) {
        const float curTop = *pTop;
        const float curAccel = *pAccel;
        const float curBrake = *pBrake;
        const float curGrip = *pGrip;
        if (!(curTop >= 40.0f && curTop <= 360.0f &&
              curAccel >= 1.0f && curAccel <= 18.0f &&
              curBrake >= 35.0f && curBrake <= 260.0f &&
              curGrip >= 0.4f && curGrip <= 3.5f)) {
            return;
        }
        restoreCarDescDriftLocked();
        g_acPhys = AcCarPhysicsState{};
        g_acPhys.perfPtr = perf;
        g_acPhys.carDescPtr = carDesc;
        g_acPhys.origTopMph = curTop;
        g_acPhys.origAccelS = curAccel;
        g_acPhys.origBrakeFt = curBrake;
        g_acPhys.origGripG = curGrip;
        if (canWriteDrift) {
            g_acPhys.origUsMinSpd = *reinterpret_cast<const float*>(carDesc + kCarDescUsMinSpdOff);
            g_acPhys.origUsMaxSpd = *reinterpret_cast<const float*>(carDesc + kCarDescUsMaxSpdOff);
            g_acPhys.origUsMinFac = *reinterpret_cast<const float*>(carDesc + kCarDescUsMinFacOff);
            g_acPhys.origUsMaxFac = *reinterpret_cast<const float*>(carDesc + kCarDescUsMaxFacOff);
            g_acPhys.origOversteer = *reinterpret_cast<const float*>(carDesc + kCarDescOversteerOff);
            g_acPhys.origOversteerBrk = *reinterpret_cast<const float*>(carDesc + kCarDescOversteerBrkOff);
            g_acPhys.origSideForce = *reinterpret_cast<const float*>(carDesc + kCarDescSideForceOff);
            g_acPhys.hasDriftSnapshot = true;
        }
        g_acPhys.appliedDriftMode = 0;
    }

    if (!wantAcPhysics && !wantDrift) {
        if (g_acPhys.applied && g_acPhys.perfPtr == perf) {
            *pTop = g_acPhys.origTopMph;
            *pAccel = g_acPhys.origAccelS;
            *pBrake = g_acPhys.origBrakeFt;
            *pGrip = g_acPhys.origGripG;
            restoreCarDescDriftLocked();
            g_acPhys.applied = false;
            g_acPhys.appliedAc = false;
            g_acPhys.appliedDriftMode = 0;
            g_acPhys.appliedSurfaceType = 0;
            g_acPhys.appliedSurfBucket = 0;
            g_acPhys.modId[0] = '\0';
        }
        restoreGearboxLocked();
        return;
    }

    const char* curModId = (wantAcPhysics && activeCar != nullptr) ? activeCar->id : "";
    const uint64_t nowPhysTick = armGetSystemTick();
    const bool surfDebounceReady =
        (g_acPhys.lastSurfaceWriteTick == 0) ||
        (armTicksToNs(nowPhysTick - g_acPhys.lastSurfaceWriteTick) >= 120000000ULL);
    const bool hardChanged =
        (!g_acPhys.applied || g_acPhys.appliedAc != wantAcPhysics ||
         g_acPhys.appliedDriftMode != wantDriftMode ||
         g_acPhys.appliedWeatherEff != curWeatherEff ||
         std::strcmp(g_acPhys.modId, curModId) != 0);
    const bool surfChanged =
        (g_acPhys.appliedSurfaceType != liveSurf ||
         g_acPhys.appliedSurfBucket != curSurfBucket) && surfDebounceReady;
    const bool needRecompute = hardChanged || surfChanged;

    if (needRecompute) {
        float newTop = g_acPhys.origTopMph;
        float newAccel = g_acPhys.origAccelS;
        float newBrake = g_acPhys.origBrakeFt;
        float newGrip = g_acPhys.origGripG;

        if (wantAcPhysics && activeCar != nullptr) {
            const float ps = clampF(activeCar->powerScale, 0.35f, 3.00f);
            const float bs = clampF(activeCar->brakeScale, 0.45f, 2.50f);

            newTop = (activeCar->topSpeedKmh >= 50.0f)
                         ? (activeCar->topSpeedKmh * 0.621371f)
                         : (g_acPhys.origTopMph * std::sqrt(ps));
            newTop = clampF(newTop, 50.0f, 310.0f);

            const float topComp = std::pow(g_acPhys.origTopMph / newTop, 0.208f);
            newAccel = clampF((g_acPhys.origAccelS / ps) * topComp, 1.35f, 12.50f);
            newBrake = clampF(g_acPhys.origBrakeFt / bs, 46.0f, 195.0f);
            const float gripMult = clampF(0.72f + 0.28f * bs + 0.08f * (ps - 1.0f), 0.78f, 1.85f);
            newGrip = clampF(g_acPhys.origGripG * gripMult, 0.72f, 2.35f);
        }

        // Dynamic Road Surface Grip & Braking Physics (per-wheel FMC + track surface metadata)
        float surfGripMult = 1.0f;
        float surfBrakeMult = 1.0f;
        float surfAccelMult = 1.0f;
        float looseOversteerFloor = 0.0f;
        float looseOversteerBrkFloor = 0.0f;
        float looseSideForceFloor = 0.0f;

        // Per-wheel contact blend when wheels cross onto gravel/dirt/grass/kerb
        const int nonRoadWheels = std::min(4, wGravel + wDirt + wGrass + wKerb);
        if (nonRoadWheels > 0) {
            const float gFrac = static_cast<float>(wGravel) * 0.25f;
            const float dFrac = static_cast<float>(wDirt) * 0.25f;
            const float grFrac = static_cast<float>(wGrass) * 0.25f;
            const float kFrac = static_cast<float>(wKerb) * 0.25f;
            const float rFrac = std::max(0.0f, 1.0f - gFrac - dFrac - grFrac - kFrac);
            const float gGrip = isRallyCar ? 0.88f : (isAwd ? 0.84f : 0.77f);
            const float dGrip = isRallyCar ? 0.85f : (isAwd ? 0.80f : 0.72f);
            const float grGrip = isAwd ? 0.72f : 0.65f;
            const float kGrip = 0.92f;
            const float rGrip = (liveSurf == 4) ? 0.95f : (liveSurf == 5 ? (isRallyCar ? 0.78f : (isAwd ? 0.72f : 0.62f)) : 1.0f);
            surfGripMult = rFrac * rGrip + gFrac * gGrip + dFrac * dGrip + grFrac * grGrip + kFrac * kGrip;
            surfBrakeMult = rFrac * 1.0f + gFrac * (isRallyCar ? 1.15f : 1.24f) +
                            dFrac * (isRallyCar ? 1.20f : 1.30f) + grFrac * 1.34f + kFrac * 1.04f;
            surfAccelMult = rFrac * 1.0f + gFrac * ((isAwd || isRallyCar) ? 0.96f : 1.05f) +
                            dFrac * ((isAwd || isRallyCar) ? 0.97f : 1.08f) + grFrac * (isAwd ? 1.04f : 1.12f) +
                            kFrac * 1.0f;
        } else if (liveSurf == 1) {
            // Full gravel stage road
            surfGripMult = isRallyCar ? 0.88f : (isAwd ? 0.84f : 0.77f);
            surfBrakeMult = isRallyCar ? 1.15f : 1.24f;
            surfAccelMult = (isAwd || isRallyCar) ? 0.96f : 1.05f;
        } else if (liveSurf == 2) {
            // Full dirt / clay stage road
            surfGripMult = isRallyCar ? 0.85f : (isAwd ? 0.80f : 0.72f);
            surfBrakeMult = isRallyCar ? 1.20f : 1.30f;
            surfAccelMult = (isAwd || isRallyCar) ? 0.97f : 1.08f;
        } else if (liveSurf == 3) {
            surfGripMult = isAwd ? 0.72f : 0.65f;
            surfBrakeMult = 1.34f;
            surfAccelMult = isAwd ? 1.04f : 1.12f;
        } else if (liveSurf == 4) {
            // Concrete airfield / bridge deck
            surfGripMult = 0.95f;
            surfBrakeMult = 1.03f;
        } else if (liveSurf == 5) {
            // Snow / ice rally stage
            surfGripMult = isRallyCar ? 0.78f : (isAwd ? 0.72f : 0.62f);
            surfBrakeMult = isRallyCar ? 1.32f : 1.42f;
            surfAccelMult = (isAwd || isRallyCar) ? 1.02f : 1.14f;
        }

        if (liveSurf == 1 || wGravel >= 2) {
            looseOversteerFloor = 0.48f;
            looseOversteerBrkFloor = 0.66f;
            looseSideForceFloor = 1.34f;
        } else if (liveSurf == 2 || wDirt >= 2) {
            looseOversteerFloor = 0.52f;
            looseOversteerBrkFloor = 0.70f;
            looseSideForceFloor = 1.36f;
        } else if (liveSurf == 5) {
            looseOversteerFloor = 0.54f;
            looseOversteerBrkFloor = 0.72f;
            looseSideForceFloor = 1.38f;
        }

        newGrip = clampF(newGrip * surfGripMult, 0.48f, 2.35f);
        newBrake = clampF(newBrake * surfBrakeMult, 46.0f, 260.0f);
        newAccel = clampF(newAccel * surfAccelMult, 1.25f, 14.00f);

        // Layer 4-Mode Drift & Rally Handling Suite cleanly on top of stock / AC / surface stats!
        float newUsMinFac = g_acPhys.origUsMinFac;
        float newUsMaxFac = g_acPhys.origUsMaxFac;
        float newOversteer = g_acPhys.origOversteer;
        float newOversteerBrk = g_acPhys.origOversteerBrk;
        float newSideForce = g_acPhys.origSideForce;
        bool writeCarDescHandling = false;

        if (wantDriftMode == static_cast<int>(platform::DriftPhysicsMode::StreetDrift)) {
            // Sport Slide: progressive tail-out breakaway + wide forgiving counter-steer catch
            newGrip = clampF(newGrip * 0.93f, 0.50f, 2.35f);
            newOversteer = 0.44f;
            newOversteerBrk = 0.62f;
            newSideForce = 1.35f;
            newUsMinFac = 1.08f;
            newUsMaxFac = 1.04f;
            writeCarDescHandling = true;
        } else if (wantDriftMode == static_cast<int>(platform::DriftPhysicsMode::ProDrift)) {
            // Pro RWD Drift: deep sustained drift angle + snappy front bite & exit punch
            newGrip = clampF(newGrip * 0.86f, 0.48f, 2.35f);
            newAccel = clampF(newAccel * 0.92f, 1.25f, 14.00f);
            newOversteer = 0.64f;
            newOversteerBrk = 0.80f;
            newSideForce = 1.56f;
            newUsMinFac = 1.18f;
            newUsMaxFac = 1.12f;
            writeCarDescHandling = true;
        } else if (wantDriftMode == static_cast<int>(platform::DriftPhysicsMode::RallyLoose)) {
            // Rally Loose: Scandinavian-flick brake rotation + stable 4-wheel gravel power-slide
            const bool onLoose = (liveSurf == 1 || liveSurf == 2 || liveSurf == 5);
            newGrip = clampF(newGrip * (onLoose ? 0.92f : 0.85f), 0.48f, 2.35f);
            newAccel = clampF(newAccel * 0.94f, 1.25f, 14.00f);
            newOversteer = 0.56f;
            newOversteerBrk = 0.76f;
            newSideForce = 1.44f;
            newUsMinFac = 1.14f;
            newUsMaxFac = 1.08f;
            writeCarDescHandling = true;
        } else if (looseOversteerFloor > 0.0f) {
            // Stock mode on Gravel/Dirt/Snow: natural loose-surface tail slip instead of on-rails tarmac!
            newOversteer = std::max(g_acPhys.origOversteer, looseOversteerFloor);
            newOversteerBrk = std::max(g_acPhys.origOversteerBrk, looseOversteerBrkFloor);
            newSideForce = std::max(g_acPhys.origSideForce, looseSideForceFloor);
            newUsMinFac = std::max(g_acPhys.origUsMinFac, 1.06f);
            newUsMaxFac = std::max(g_acPhys.origUsMaxFac, 1.03f);
            writeCarDescHandling = true;
        }

        // Dynamic Weather x Surface x Hydroplaning Grip Synergy!
        if (curWeatherEff == 3) {
            newGrip = clampF(newGrip * 0.97f, 0.48f, 2.35f);
        } else if (curWeatherEff == 4) {
            float rainGrip = 0.87f - static_cast<float>(hydroBucket) * 0.012f;
            if (isAwd || isRallyCar) rainGrip += 0.03f;
            if (liveSurf == 1 || liveSurf == 2) rainGrip *= 0.94f;  // Wet muddy gravel/dirt
            newGrip = clampF(newGrip * rainGrip, 0.46f, 2.35f);
            newBrake = clampF(newBrake * ((liveSurf == 1 || liveSurf == 2) ? 1.20f : 1.14f), 46.0f, 260.0f);
        } else if (curWeatherEff == 5) {
            float stormGrip = 0.79f - static_cast<float>(hydroBucket) * 0.013f;
            if (isAwd || isRallyCar) stormGrip += 0.03f;
            if (liveSurf == 1 || liveSurf == 2) stormGrip *= 0.92f;  // Heavy storm mud
            newGrip = clampF(newGrip * stormGrip, 0.44f, 2.35f);
            newBrake = clampF(newBrake * ((liveSurf == 1 || liveSurf == 2) ? 1.34f : 1.26f), 46.0f, 260.0f);
        }

        const bool sigDelta =
            hardChanged ||
            std::fabs(newGrip - g_acPhys.appliedGripG) >= 0.015f ||
            std::fabs(newBrake - g_acPhys.appliedBrakeFt) >= 1.5f ||
            (g_acPhys.appliedSurfaceType != liveSurf);
        if (sigDelta) {
            *pTop = newTop;
            *pAccel = newAccel;
            *pBrake = newBrake;
            *pGrip = newGrip;
            if (canWriteDrift && g_acPhys.hasDriftSnapshot) {
                if (writeCarDescHandling) {
                    *reinterpret_cast<float*>(carDesc + kCarDescUsMinFacOff) = newUsMinFac;
                    *reinterpret_cast<float*>(carDesc + kCarDescUsMaxFacOff) = newUsMaxFac;
                    *reinterpret_cast<float*>(carDesc + kCarDescOversteerOff) = newOversteer;
                    *reinterpret_cast<float*>(carDesc + kCarDescOversteerBrkOff) = newOversteerBrk;
                    *reinterpret_cast<float*>(carDesc + kCarDescSideForceOff) = newSideForce;
                    g_acPhys.driftWritten = true;
                } else {
                    restoreCarDescDriftLocked();
                }
            }
            if (surfChanged) {
                g_acPhys.lastSurfaceWriteTick = nowPhysTick;
            }

            const bool acChanged = (!g_acPhys.appliedAc && wantAcPhysics) ||
                                   (wantAcPhysics && std::strcmp(g_acPhys.modId, curModId) != 0);
            const bool driftChanged = (g_acPhys.appliedDriftMode != wantDriftMode);

            g_acPhys.appliedTopMph = newTop;
            g_acPhys.appliedAccelS = newAccel;
            g_acPhys.appliedBrakeFt = newBrake;
            g_acPhys.appliedGripG = newGrip;
            g_acPhys.appliedUsMinFac = newUsMinFac;
            g_acPhys.appliedUsMaxFac = newUsMaxFac;
            g_acPhys.appliedOversteer = newOversteer;
            g_acPhys.appliedOversteerBrk = newOversteerBrk;
            g_acPhys.appliedSideForce = newSideForce;
            g_acPhys.appliedDriftMode = wantDriftMode;
            g_acPhys.appliedWeatherEff = curWeatherEff;
            g_acPhys.appliedSurfaceType = liveSurf;
            g_acPhys.appliedSurfBucket = curSurfBucket;
            g_acPhys.appliedAc = wantAcPhysics;
            std::snprintf(g_acPhys.modId, sizeof(g_acPhys.modId), "%s", curModId);
            g_acPhys.applied = true;
            if (acChanged) g_acPhys.gbApplied = false;

            if (acChanged && activeCar != nullptr) {
                char diag[280];
                std::snprintf(
                    diag, sizeof(diag),
                    "car=%s bhp=%.0f mass=%.0f drv=%s rally=%d gears=%d ev=%d top=%.1f->%.1fmph accel=%.2f->%.2fs brake=%.1f->%.1fft grip=%.2f->%.2fg",
                    activeCar->id, static_cast<double>(activeCar->bhp),
                    static_cast<double>(activeCar->massKg),
                    activeCar->drivetrain[0] ? activeCar->drivetrain : "RWD",
                    isRallyCar ? 1 : 0,
                    activeCar->gears, activeCar->isEv ? 1 : 0,
                    static_cast<double>(g_acPhys.origTopMph), static_cast<double>(newTop),
                    static_cast<double>(g_acPhys.origAccelS), static_cast<double>(newAccel),
                    static_cast<double>(g_acPhys.origBrakeFt), static_cast<double>(newBrake),
                    static_cast<double>(g_acPhys.origGripG), static_cast<double>(newGrip));
                appendGuestBootLine(kTimeTrialLogPath, "ac-physics-applied", frame, 0, diag);
            }
            if (driftChanged && canWriteDrift) {
                char ddiag[240];
                std::snprintf(
                    ddiag, sizeof(ddiag),
                    "mode=%s car=%s surf=%d oversteer=%.2f brk=%.2f sideForce=%.2f us=[%.2f,%.2f] grip=%.2f->%.2f",
                    platform::driftPhysicsModeName(sw.driftPhysicsMode),
                    curModId[0] != '\0' ? curModId : "stock",
                    liveSurf,
                    static_cast<double>(newOversteer), static_cast<double>(newOversteerBrk),
                    static_cast<double>(newSideForce), static_cast<double>(newUsMinFac),
                    static_cast<double>(newUsMaxFac),
                    static_cast<double>(g_acPhys.origGripG), static_cast<double>(newGrip));
                appendGuestBootLine(kTimeTrialLogPath, "drift-physics-applied", frame, 0, ddiag);
                flushGuestBootLog(kTimeTrialLogPath);
            }
        } else {
            g_acPhys.appliedSurfBucket = curSurfBucket;
            g_acPhys.lastSurfaceWriteTick = nowPhysTick;
        }
    } else {
        // Re-assert if RR3 recalculated CarPerformance mid-race (e.g. damage/service tick).
        if (std::fabs(*pTop - g_acPhys.appliedTopMph) > 0.25f) *pTop = g_acPhys.appliedTopMph;
        if (std::fabs(*pAccel - g_acPhys.appliedAccelS) > 0.02f) *pAccel = g_acPhys.appliedAccelS;
        if (std::fabs(*pBrake - g_acPhys.appliedBrakeFt) > 0.25f) *pBrake = g_acPhys.appliedBrakeFt;
        if (std::fabs(*pGrip - g_acPhys.appliedGripG) > 0.01f) *pGrip = g_acPhys.appliedGripG;
        if (canWriteDrift && g_acPhys.hasDriftSnapshot && g_acPhys.driftWritten) {
            auto* pOs = reinterpret_cast<float*>(carDesc + kCarDescOversteerOff);
            auto* pOsB = reinterpret_cast<float*>(carDesc + kCarDescOversteerBrkOff);
            auto* pSf = reinterpret_cast<float*>(carDesc + kCarDescSideForceOff);
            if (std::fabs(*pOs - g_acPhys.appliedOversteer) > 0.01f) *pOs = g_acPhys.appliedOversteer;
            if (std::fabs(*pOsB - g_acPhys.appliedOversteerBrk) > 0.01f) *pOsB = g_acPhys.appliedOversteerBrk;
            if (std::fabs(*pSf - g_acPhys.appliedSideForce) > 0.01f) *pSf = g_acPhys.appliedSideForce;
        }
    }

    if (!wantAcPhysics) {
        restoreGearboxLocked();
        return;
    }

    // --- Live RR3 Gearbox Override (EV 1-speed direct drive, Taycan 2-speed, real AC gear counts) ---
    const uintptr_t gb = *reinterpret_cast<const uintptr_t*>(carAddr + kCarGearboxPtrOff);
    if (gb == 0 || !isWritableRange(gb, 0xC0)) {
        return;
    }
    const uintptr_t gbDesc = *reinterpret_cast<const uintptr_t*>(gb + kGbCarDescPtrOff);
    if (gbDesc != carDesc) {
        return;
    }
    auto* pNumGears = reinterpret_cast<int32_t*>(gb + kGbNumGearsOff);
    auto* pCurGear = reinterpret_cast<int32_t*>(gb + kGbCurGearOff);
    auto* pPendGear = reinterpret_cast<int32_t*>(gb + kGbPendingGearOff);
    auto* pDownRpm = reinterpret_cast<float*>(gb + kGbDownshiftRpmOff);
    auto* pRedline = reinterpret_cast<float*>(gb + kGbRedlineRpmOff);
    auto* pGbMaxSpd = reinterpret_cast<float*>(gb + kGbMaxSpeedOff);
    const uintptr_t fracsPtr = *reinterpret_cast<const uintptr_t*>(gb + kGbFracsPtrOff);

    if (g_acPhys.gbPtr != gb) {
        const int32_t rawNg = *pNumGears;
        const float rawDown = *pDownRpm;
        const float rawRed = *pRedline;
        const float rawMaxS = *pGbMaxSpd;
        if (rawNg < 1 || rawNg > 9 || fracsPtr == 0 ||
            !isWritableRange(fracsPtr, static_cast<size_t>(rawNg) * sizeof(float)) ||
            !(rawRed >= 2000.0f && rawRed <= 35000.0f) ||
            !(rawMaxS >= 2000.0f && rawMaxS <= 100000.0f)) {
            return;
        }
        g_acPhys.gbPtr = gb;
        g_acPhys.gbFracsPtr = fracsPtr;
        g_acPhys.origGearDataTable = *reinterpret_cast<const uintptr_t*>(gb + kGbGearDataTableOff);
        g_acPhys.gearDataTableNulled = false;
        g_acPhys.origNumGears = rawNg;
        g_acPhys.origDownshiftRpm = rawDown;
        g_acPhys.origGbMaxSpeed = rawMaxS;
        const auto* fracs = reinterpret_cast<const float*>(fracsPtr);
        for (int i = 0; i < rawNg; ++i) {
            g_acPhys.origGearFracs[i] = fracs[i];
        }
        g_acPhys.gbApplied = false;
    }

    if (!g_acPhys.gbApplied && g_acPhys.origNumGears >= 1 && fracsPtr == g_acPhys.gbFracsPtr &&
        isWritableRange(fracsPtr, static_cast<size_t>(g_acPhys.origNumGears) * sizeof(float))) {
        int wantGears = activeCar->gears;
        if (wantGears <= 0 && activeCar->isEv) wantGears = 1;
        if (wantGears <= 0) wantGears = g_acPhys.origNumGears;
        const int effGears = std::max(1, std::min(wantGears, g_acPhys.origNumGears));

        float newFracs[10]{};
        const float redline = std::max(3000.0f, *pRedline);
        float newDownRpm = g_acPhys.origDownshiftRpm;
        const float newGbMax = clampF(g_acPhys.appliedTopMph * 117.0f, 5850.0f, 36270.0f);

        if (effGears == 1) {
            // 1-speed EV / direct-drive: 1st gear spans 0 -> 100% top speed, ZERO upshifts/downshifts!
            for (int i = 0; i < g_acPhys.origNumGears; ++i) {
                newFracs[i] = 1.0f;
            }
        } else if (effGears == 2) {
            // 2-speed EV (e.g. Porsche Taycan Turbo GT / Audi RS e-tron GT): single 1->2 shift at f1 * topSpeed!
            const float f1 = (activeCar->gearFracCount >= 2 &&
                              activeCar->gearFracs[0] >= 0.25f &&
                              activeCar->gearFracs[0] <= 0.72f)
                                 ? activeCar->gearFracs[0]
                                 : 0.48f;
            newFracs[0] = f1;
            for (int i = 1; i < g_acPhys.origNumGears; ++i) {
                newFracs[i] = 1.0f;
            }
            // Guarantee Gearbox::getGearForSpeed (0x15a4fd8) accepts the 1->2 upshift with clean 12% hysteresis.
            newDownRpm = std::min(g_acPhys.origDownshiftRpm, std::max(1200.0f, redline * f1 * 0.72f));
        } else {
            if (activeCar->gearFracCount == effGears) {
                float prev = 0.08f;
                for (int i = 0; i < effGears; ++i) {
                    const float hi = (i == effGears - 1) ? 1.0f : 0.97f;
                    const float fv = (i == effGears - 1) ? 1.0f : clampF(activeCar->gearFracs[i], prev + 0.04f, hi);
                    newFracs[i] = fv;
                    prev = fv;
                }
            } else if (activeCar->gearFracCount > effGears && activeCar->gearFracCount <= 9) {
                // Smoothly resample 7/8/9-speed AC gear ratios onto donor's slot count (e.g. 6)
                // so real AC top-gear spacing is preserved instead of discarded!
                float prev = 0.08f;
                for (int i = 0; i < effGears; ++i) {
                    const float hi = (i == effGears - 1) ? 1.0f : 0.97f;
                    const float pos = (effGears > 1)
                                          ? (static_cast<float>(i) * static_cast<float>(activeCar->gearFracCount - 1) /
                                             static_cast<float>(effGears - 1))
                                          : 0.0f;
                    const int i0 = std::clamp(static_cast<int>(pos), 0, activeCar->gearFracCount - 1);
                    const int i1 = std::min(activeCar->gearFracCount - 1, i0 + 1);
                    const float t = pos - static_cast<float>(i0);
                    const float interp = activeCar->gearFracs[i0] * (1.0f - t) + activeCar->gearFracs[i1] * t;
                    const float fv = (i == effGears - 1) ? 1.0f : clampF(interp, prev + 0.04f, hi);
                    newFracs[i] = fv;
                    prev = fv;
                }
            } else if (effGears == g_acPhys.origNumGears) {
                for (int i = 0; i < effGears; ++i) {
                    newFracs[i] = g_acPhys.origGearFracs[i];
                }
            } else {
                for (int i = 0; i < effGears; ++i) {
                    const float t = static_cast<float>(i) / static_cast<float>(std::max(1, effGears - 1));
                    newFracs[i] = (i == effGears - 1) ? 1.0f : (0.26f + 0.74f * std::pow(t, 1.22f));
                }
            }
            for (int i = effGears; i < g_acPhys.origNumGears; ++i) {
                newFracs[i] = 1.0f;
            }
            // Keep downshiftRpm safely below the widest gear step so upshifts never stall.
            float minStepRatio = 1.0f;
            for (int i = 0; i + 1 < effGears; ++i) {
                const float r = newFracs[i] / std::max(0.10f, newFracs[i + 1]);
                if (r < minStepRatio) minStepRatio = r;
            }
            newDownRpm = std::min(g_acPhys.origDownshiftRpm, std::max(1500.0f, redline * minStepRatio * 0.80f));
        }

        auto* fracs = reinterpret_cast<float*>(fracsPtr);
        for (int i = 0; i < g_acPhys.origNumGears; ++i) {
            fracs[i] = newFracs[i];
            g_acPhys.appliedGearFracs[i] = newFracs[i];
        }
        // Null Gearbox+0x48 (CarDesc+0x5d0 gearDataTable) when applying custom AC gear ratios
        // so RR3's 0x15a4d7c / 0x15a4e64 / 0x15a50c8 always consults our patched Gearbox+0x38
        // (gearTopSpeedFractions) and Gearbox+0x28 (numGears) instead of bypassing them!
        if (g_acPhys.origGearDataTable != 0) {
            *reinterpret_cast<uintptr_t*>(gb + kGbGearDataTableOff) = 0;
            g_acPhys.gearDataTableNulled = true;
        }
        *pNumGears = effGears;
        *pDownRpm = newDownRpm;
        *pGbMaxSpd = newGbMax;
        if (*pCurGear >= effGears) *pCurGear = effGears - 1;
        if (*pPendGear >= effGears) *pPendGear = effGears - 1;
        // Also immediately enforce AUTO (0) when a 1-speed EV just transitioned numGears -> 1.
        if (effGears == 1 && isWritableRange(gb + kGbGearSelectModeOff, 4)) {
            *reinterpret_cast<int32_t*>(gb + kGbGearSelectModeOff) = 0;
        }

        g_acPhys.appliedNumGears = effGears;
        g_acPhys.appliedDownshiftRpm = newDownRpm;
        g_acPhys.appliedGbMaxSpeed = newGbMax;
        g_acPhys.gbApplied = true;

        char gdiag[256];
        std::snprintf(
            gdiag, sizeof(gdiag),
            "car=%s gears=%d->%d(ac=%d) ev=%d f0=%.3f f1=%.3f downRpm=%.0f->%.0f maxSpd=%.0f->%.0f tblNull=%d",
            activeCar->id, g_acPhys.origNumGears, effGears, activeCar->gears,
            activeCar->isEv ? 1 : 0,
            static_cast<double>(newFracs[0]),
            static_cast<double>(effGears >= 2 ? newFracs[1] : newFracs[0]),
            static_cast<double>(g_acPhys.origDownshiftRpm), static_cast<double>(newDownRpm),
            static_cast<double>(g_acPhys.origGbMaxSpeed), static_cast<double>(newGbMax),
            g_acPhys.gearDataTableNulled ? 1 : 0);
        appendGuestBootLine(kTimeTrialLogPath, "ac-gearbox-applied", frame, 0, gdiag);
    } else if (g_acPhys.gbApplied) {
        // Re-assert if RR3 resets Gearbox mid-race (e.g. instant restart).
        if (*pNumGears != g_acPhys.appliedNumGears) *pNumGears = g_acPhys.appliedNumGears;
        if (g_acPhys.gearDataTableNulled &&
            *reinterpret_cast<const uintptr_t*>(gb + kGbGearDataTableOff) != 0) {
            *reinterpret_cast<uintptr_t*>(gb + kGbGearDataTableOff) = 0;
        }
        if (std::fabs(*pDownRpm - g_acPhys.appliedDownshiftRpm) > 5.0f) *pDownRpm = g_acPhys.appliedDownshiftRpm;
        if (std::fabs(*pGbMaxSpd - g_acPhys.appliedGbMaxSpeed) > 10.0f) *pGbMaxSpd = g_acPhys.appliedGbMaxSpeed;
        if (*pCurGear >= g_acPhys.appliedNumGears) *pCurGear = g_acPhys.appliedNumGears - 1;
        if (*pPendGear >= g_acPhys.appliedNumGears) *pPendGear = g_acPhys.appliedNumGears - 1;
        if (g_acPhys.appliedNumGears == 1 && isWritableRange(gb + kGbGearSelectModeOff, 4)) {
            *reinterpret_cast<int32_t*>(gb + kGbGearSelectModeOff) = 0;
        }
    }

    // Publish real-time live Gearbox gear & RPM fraction for 3D cockpit dashboards & HUD.
    const float curRpm = *reinterpret_cast<const float*>(gb + kGbCurRpmOff);
    const float redRpm = std::max(2000.0f, *pRedline);
    const int32_t liveG = *pCurGear;
    const int32_t liveNg = *pNumGears;
    const bool isRev = isReadableRange(carAddr + kCarReversingOff, 1) &&
                       (*reinterpret_cast<const uint8_t*>(carAddr + kCarReversingOff) != 0);
    const int32_t liveMode = isReadableRange(gb + kGbGearSelectModeOff, 4)
                                 ? *reinterpret_cast<const int32_t*>(gb + kGbGearSelectModeOff)
                                 : 0;
    mutexLock(&g_ttMutex);
    g_live.hasLiveGearbox = (liveNg >= 1 && liveNg <= 9);
    g_live.liveGear = liveG;
    g_live.liveNumGears = liveNg;
    g_live.liveRpm = curRpm;
    g_live.liveRpmFrac = clampF(curRpm / redRpm, 0.0f, 1.0f);
    g_live.liveReversing = isRev;
    g_live.liveShiftMode = liveMode;
    mutexUnlock(&g_ttMutex);
}

void updateTimeTrialTelemetry(unsigned long long frame) {
    const uintptr_t G = raceStateResolveGlobal();
    int32_t sceneState = 0;
    if (G != 0 && isReadableRange(G + kGlobalSceneStateOff, 4)) {
        sceneState = *reinterpret_cast<const int32_t*>(G + kGlobalSceneStateOff);
    }

    const bool inRace = (sceneState == 1);
    if (inRace) {
        modManagerSetTrackOverlayLaunching(false);
    }
    bool kmhUnits = true;
    if (G != 0 && isReadableRange(G + kGlobalKilometerUnitsOff, 1)) {
        kmhUnits = (*reinterpret_cast<const uint8_t*>(G + kGlobalKilometerUnitsOff) != 0);
    }
    const bool inRaceChanged = false;
    (void)inRaceChanged;
    bool shouldDisarmTrackOverlay = false;
    mutexLock(&g_ttMutex);
    g_live.inRaceScene = inRace;
    g_live.useKilometerUnits = kmhUnits;
    if (g_live.lastEventFrames > 0) --g_live.lastEventFrames;
    const bool active = g_live.sessionActive;
    if (sceneState == 3) {
        if (active) {
            // User exited back to main menu via game UI — restore Career/Stock passthrough!
            g_live.sessionActive = false;
            g_live.isCustomCup = false;
            g_customGridPosOverride.store(0, std::memory_order_release);
        }
        if (modManagerTrackOverlayArmed()) {
            shouldDisarmTrackOverlay = true;
        }
    } else if (inRace && !active && modManagerTrackOverlayArmed()) {
        // Normal Career race started — ensure AC track overlay is disarmed.
        shouldDisarmTrackOverlay = true;
    }
    mutexUnlock(&g_ttMutex);
    if (shouldDisarmTrackOverlay) {
        modManagerSetTrackOverlayArmed(false);
        if (G != 0 && isWritableRange(G + kGlobalQuickLaunchFlagOff, 4)) {
            *reinterpret_cast<int32_t*>(G + kGlobalQuickLaunchFlagOff) = 0;
        }
    }
    if (sceneState == 3 && g_draftTweakActive && loaderMainImageMapped()) {
        applyDraftingTweakables(resolveMainImageLoadBias(), false, true, frame);
    }

    if (!g_chaseCamHookLogged && g_chaseCamActiveHits.load(std::memory_order_relaxed) > 0) {
        g_chaseCamHookLogged = true;
        char cd[160];
        std::snprintf(cd, sizeof(cd),
                      "style=%s active_hits=%d total_hits=%d",
                      platform::chaseCamStyleName(switchPlatformSettings().chaseCamStyle),
                      g_chaseCamActiveHits.load(std::memory_order_relaxed),
                      g_chaseCamHits.load(std::memory_order_relaxed));
        appendGuestBootLine(kTimeTrialLogPath, "chase-cam-active", frame, 0, cd);
        flushGuestBootLog(kTimeTrialLogPath);
    }

    if (!g_gridHookLogged && g_customGridPosOverride.load(std::memory_order_relaxed) > 0) {
        const int aHits = g_gridApplyHits.load(std::memory_order_relaxed);
        const int pHits = g_gridPlaceHits.load(std::memory_order_relaxed);
        if (aHits > 0 || pHits > 0) {
            g_gridHookLogged = true;
            char gd[192];
            std::snprintf(gd, sizeof(gd),
                          "desired=P%d applied=P%d placed=P%d total=%d apply_hits=%d place_hits=%d",
                          g_customGridPosOverride.load(std::memory_order_relaxed),
                          g_gridLastAppliedSlot.load(std::memory_order_relaxed),
                          g_gridLastPlacedSlot.load(std::memory_order_relaxed),
                          g_gridLastTotalCars.load(std::memory_order_relaxed),
                          aHits, pHits);
            appendGuestBootLine(kTimeTrialLogPath, "custom-race-grid-applied", frame, 0, gd);
        }
    }

    if (!inRace) {
        g_hasPrevCarPos = false;
        g_prevPhysSpeedMph = 0.0f;
        g_prevPhysSpeedTick = 0;
        g_camSpeedMphMilli.store(0, std::memory_order_relaxed);
        g_camSlipMilliRad.store(0, std::memory_order_relaxed);
        g_camDecelMilli.store(0, std::memory_order_relaxed);
        mutexLock(&g_ttMutex);
        g_live.speedKph = 0.0f;
        g_live.speedMph = 0.0f;
        g_live.slipAngleDeg = 0.0f;
        mutexUnlock(&g_ttMutex);
        return;
    }

    if (active) {
        syncSplineCache();
    }
    const RaceStateSample& rs = raceStateSample();
    // Read live 1-based player race position directly from RR3's GameMode RacePositionTracker
    // (ELF 0xff9f14 / 0x1013404: GameMode + 0x24C = totalActiveRacers, *(GameMode + 0x268) = int32_t* pos[carIdx]).
    int liveRacePosNow = 0;
    if (rs.gameMode != 0 && isReadableRange(rs.gameMode + 0x24CULL, 0x28)) {
        const int32_t totalRacers =
            *reinterpret_cast<const int32_t*>(rs.gameMode + 0x24CULL);
        const uintptr_t posArr =
            *reinterpret_cast<const uintptr_t*>(rs.gameMode + 0x268ULL);
        if (totalRacers >= 2 && totalRacers <= 24 &&
            posArr != 0 && isReadableRange(posArr, sizeof(int32_t))) {
            const int32_t p0 = *reinterpret_cast<const int32_t*>(posArr);
            if (p0 >= 0 && p0 < totalRacers) {
                liveRacePosNow = p0 + 1;
            }
        }
    }
    int idx = rs.activeIndex;
    if (idx < 0 || idx >= rs.metricsCount) {
        for (int i = 0; i < rs.metricsCount; ++i) {
            if (rs.metrics[i].valid && rs.metrics[i].carAddress != 0) {
                idx = i;
                break;
            }
        }
    }
    if (idx < 0 || idx >= rs.metricsCount) {
        return;
    }

    const RaceMetricsSample& m = rs.metrics[idx];
    const bool posOk = m.positionPlausible;
    const double cx = static_cast<double>(m.carX) / 256.0;
    const double cyRaw = static_cast<double>(m.carY) / 256.0;
    const uint64_t nowTick = armGetSystemTick();

    // v0.42.0: Exact live speed & physical drift slip angle directly from RR3's CarPhysicsBody
    // (Car + 0x288 -> vFwd +0x154, vLat +0x15C; 117 units == 1.0 mph, verified at 0x0c289e4).
    // Always updated regardless of world coordinate bounds so LA Canyons / Nordschleife
    // never freeze dynamic chase camera speed or drift slip angle!
    float speedMph = g_live.speedMph;
    float speedKph = g_live.speedKph;
    float slipRad = 0.0f;
    bool gotExactPhysSpeed = false;
    if (m.carAddress != 0 && isReadableRange(m.carAddress + kCarPhysicsBodyPtrOff, sizeof(uintptr_t))) {
        const uintptr_t phys = *reinterpret_cast<const uintptr_t*>(m.carAddress + kCarPhysicsBodyPtrOff);
        if (phys != 0 && isReadableRange(phys + kPhysFwdVelOff, 12)) {
            const int32_t vFwd = *reinterpret_cast<const int32_t*>(phys + kPhysFwdVelOff);
            const int32_t vLat = *reinterpret_cast<const int32_t*>(phys + kPhysLatVelOff);
            if (vFwd > -70000 && vFwd < 70000 && vLat > -70000 && vLat < 70000) {
                const float fFwd = static_cast<float>(vFwd);
                const float fLat = static_cast<float>(vLat);
                const float mag = std::hypot(fFwd, fLat);
                speedMph = mag / kPhysUnitsPerMph;
                speedKph = speedMph * kMphToKph;
                if (std::fabs(fFwd) > 585.0f) {  // > 5 mph
                    slipRad = std::atan2(fLat, std::fabs(fFwd));
                    if (slipRad < -1.05f) slipRad = -1.05f;
                    if (slipRad > 1.05f) slipRad = 1.05f;
                }
                gotExactPhysSpeed = true;
            }
        }
        // v0.88.0: Live per-wheel & aggregate FMC surface probe (CarPhysicsBody + 0xCB0..0xD70, +0xEB4)
        // fused with active AC track mod.json "surface" metadata (#125).
        int trackBaseSurface = 0;  // 0=Tarmac
        if (modManagerTrackOverlayArmed()) {
            const InstalledModInfo* activeTrack = modManagerActiveTrack();
            if (activeTrack != nullptr && activeTrack->surface[0] != '\0') {
                if (std::strcmp(activeTrack->surface, "gravel") == 0) trackBaseSurface = 1;
                else if (std::strcmp(activeTrack->surface, "dirt") == 0) trackBaseSurface = 2;
                else if (std::strcmp(activeTrack->surface, "grass") == 0) trackBaseSurface = 3;
                else if (std::strcmp(activeTrack->surface, "concrete") == 0) trackBaseSurface = 4;
                else if (std::strcmp(activeTrack->surface, "snow") == 0) trackBaseSurface = 5;
                else if (std::strcmp(activeTrack->surface, "mixed") == 0 && activeTrack->gravelPct >= 50) {
                    trackBaseSurface = 1;
                }
            }
        }
        int nRoad = 0, nGravel = 0, nDirt = 0, nGrass = 0, nKerb = 0;
        uint32_t aggMask = 0u;
        if (phys != 0 && isReadableRange(phys + kPhysWheelSurfBaseOff, 0x208)) {
            aggMask = *reinterpret_cast<const uint32_t*>(phys + kPhysAggSurfaceMaskOff);
            for (int w = 0; w < 4; ++w) {
                const uint16_t wf = static_cast<uint16_t>(
                    *reinterpret_cast<const int16_t*>(
                        phys + kPhysWheelSurfBaseOff + static_cast<uintptr_t>(w) * kPhysWheelSurfStride));
                if ((wf & kFmcBitKerb) != 0u) ++nKerb;
                else if ((wf & kFmcBitGravel) != 0u) ++nGravel;
                else if ((wf & kFmcBitDirt) != 0u) ++nDirt;
                else if ((wf & kFmcBitGrass) != 0u) ++nGrass;
                else if ((wf & kFmcBitRoad) != 0u) ++nRoad;
            }
        }
        int domSurf = trackBaseSurface;
        if (nGravel >= 2 || (nGravel >= 1 && nRoad == 0)) domSurf = 1;
        else if (nDirt >= 2 || (nDirt >= 1 && nRoad == 0)) domSurf = 2;
        else if (nGrass >= 2 || (nGrass >= 1 && nRoad == 0)) domSurf = 3;
        else if (nRoad > 0) domSurf = trackBaseSurface;
        else if ((aggMask & kFmcBitGravel) != 0u) domSurf = 1;
        else if ((aggMask & kFmcBitDirt) != 0u) domSurf = 2;
        else if ((aggMask & kFmcBitGrass) != 0u) domSurf = 3;

        float looseFrac = static_cast<float>(nGravel + nDirt + nGrass) * 0.25f +
                          static_cast<float>(nKerb) * 0.16f;
        if (domSurf == 1 || domSurf == 2) {
            if (looseFrac < 0.65f) looseFrac = 0.65f;
        } else if (domSurf == 5) {
            if (looseFrac < 0.50f) looseFrac = 0.50f;
        }
        if (looseFrac > 1.0f) looseFrac = 1.0f;
        const bool onKerbNow = (nKerb > 0) || ((aggMask & kFmcBitKerb) != 0u);

        g_liveSurfaceTypeAtomic.store(domSurf, std::memory_order_relaxed);
        next_shaders::setLiveSurfaceType(domSurf);
        g_liveLooseFracMilli.store(static_cast<int>(looseFrac * 1000.0f), std::memory_order_relaxed);
        g_liveOnKerbAtomic.store(onKerbNow ? 1 : 0, std::memory_order_relaxed);
        g_liveFmcMaskAtomic.store(aggMask, std::memory_order_relaxed);
        g_liveWheelGravelCnt.store(nGravel, std::memory_order_relaxed);
        g_liveWheelDirtCnt.store(nDirt, std::memory_order_relaxed);
        g_liveWheelGrassCnt.store(nGrass, std::memory_order_relaxed);
        g_liveWheelKerbCnt.store(nKerb, std::memory_order_relaxed);
        g_liveWheelRoadCnt.store(nRoad, std::memory_order_relaxed);
        mutexLock(&g_ttMutex);
        g_live.liveSurfaceType = domSurf;
        g_live.liveFmcMask = aggMask;
        g_live.liveLooseWheelFrac = looseFrac;
        mutexUnlock(&g_ttMutex);
    }
    if (!gotExactPhysSpeed && posOk && g_hasPrevCarPos && nowTick > g_prevSampleTick) {
        const double dtSec = static_cast<double>(armTicksToNs(nowTick - g_prevSampleTick)) * 1e-9;
        if (dtSec > 0.002 && dtSec < 0.5) {
            const double d = std::hypot(cx - g_prevCarX, cyRaw - g_prevCarY);
            const float instKph = static_cast<float>((d / dtSec) * 3.6);
            if (instKph < 550.0f) {
                speedKph = speedKph * 0.72f + instKph * 0.28f;
                speedMph = speedKph / kMphToKph;
            }
        }
    }
    if (posOk) {
        g_prevCarX = cx;
        g_prevCarY = cyRaw;
        g_prevSampleTick = nowTick;
        g_hasPrevCarPos = true;
    }

    // Publish lock-free telemetry (including physical deceleration brake signal so ZL, X, B,
    // right-stick AND handheld touchscreen braking ALL trigger the close forward camera surge!)
    float decelSig = 0.0f;
    if (g_prevPhysSpeedTick != 0 && nowTick > g_prevPhysSpeedTick) {
        const double dtSec = static_cast<double>(armTicksToNs(nowTick - g_prevPhysSpeedTick)) * 1e-9;
        if (dtSec > 0.002 && dtSec < 0.25) {
            const float decelMphPerSec = (g_prevPhysSpeedMph - speedMph) / static_cast<float>(dtSec);
            if (decelMphPerSec > 6.0f && speedMph > 5.0f) {
                const float raw = (decelMphPerSec - 6.0f) / 18.0f;
                decelSig = (raw < 0.0f) ? 0.0f : ((raw > 1.0f) ? 1.0f : raw);
            }
        }
    }
    g_prevPhysSpeedMph = speedMph;
    g_prevPhysSpeedTick = nowTick;
    g_camSpeedMphMilli.store(static_cast<int>(speedMph * 1000.0f), std::memory_order_relaxed);
    g_camSlipMilliRad.store(static_cast<int>(slipRad * 1000.0f), std::memory_order_relaxed);
    g_camDecelMilli.store(static_cast<int>(decelSig * 1000.0f), std::memory_order_relaxed);
    const float slipDeg = slipRad * 57.2957795f;

    // Log RaceCamera* adoption (Career Retry) + periodic live telemetry during automated test runs
    const int adoptedNow = g_chaseCamAdoptedCount.load(std::memory_order_relaxed);
    if (adoptedNow != g_lastLoggedAdoptedCount) {
        g_lastLoggedAdoptedCount = adoptedNow;
        char ad[160];
        std::snprintf(ad, sizeof(ad), "count=%d cam=0x%llx style=%s",
                      adoptedNow,
                      static_cast<unsigned long long>(g_camProbePtr.load(std::memory_order_relaxed)),
                      platform::chaseCamStyleName(switchPlatformSettings().chaseCamStyle));
        appendGuestBootLine(kTimeTrialLogPath, "chase-cam-adopted", frame, 0, ad);
    }
    if (g_autoCfgPresent && (frame % 20ULL == 0ULL)) {
        mutexLock(&g_ttMutex);
        const int gbGear = g_live.liveGear;
        const int gbNum = g_live.liveNumGears;
        const int gbMode = g_live.liveShiftMode;
        const int gbRev = g_live.liveReversing ? 1 : 0;
        const double gbRpm = static_cast<double>(g_live.liveRpm);
        mutexUnlock(&g_ttMutex);
        char pd[320];
        std::snprintf(
            pd, sizeof(pd),
            "cam=0x%llx view=%d style=%d kph=%.1f brk=%.2f decel=%.2f brkPull=%.2f drift=%.2f orb=%.1fdeg dist=%.1fu h=%.1fu fov=%.1f pos=(%.1f,%.2f,%.1f) activeHits=%d gear=%d/%d mode=%d rev=%d rpm=%.0f",
            static_cast<unsigned long long>(g_camProbePtr.load(std::memory_order_relaxed)),
            g_activeRaceCamView.load(std::memory_order_relaxed),
            g_chaseCamStyleAtomic.load(std::memory_order_relaxed),
            static_cast<double>(speedKph),
            static_cast<double>(g_camBrakeMilli.load(std::memory_order_relaxed)) * 0.001,
            static_cast<double>(decelSig),
            static_cast<double>(g_camProbeBrakePullMilli.load(std::memory_order_relaxed)) * 0.001,
            static_cast<double>(g_camProbeDriftMilli.load(std::memory_order_relaxed)) * 0.001,
            static_cast<double>(g_camProbeOrbLagMilliDeg.load(std::memory_order_relaxed)) * 0.001,
            static_cast<double>(g_camProbeDistMilli.load(std::memory_order_relaxed)) * 0.001,
            static_cast<double>(g_camProbeHeightMilli.load(std::memory_order_relaxed)) * 0.001,
            static_cast<double>(g_camProbeFovMilli.load(std::memory_order_relaxed)) * 0.001,
            cx,
            static_cast<double>(g_camProbeCarYMilli.load(std::memory_order_relaxed)) * 0.001,
            cyRaw,
            g_chaseCamActiveHits.load(std::memory_order_relaxed),
            gbGear, gbNum, gbMode, gbRev, gbRpm);
        appendGuestBootLine(kTimeTrialLogPath, "cam-probe", frame, 0, pd);
    }

    if (!active || !posOk) {
        mutexLock(&g_ttMutex);
        g_live.speedMph = speedMph;
        g_live.speedKph = speedKph;
        g_live.slipAngleDeg = slipDeg;
        if (liveRacePosNow > 0) g_live.liveRacePos = liveRacePosNow;
        mutexUnlock(&g_ttMutex);
        return;
    }

    // Auto-select Y sign on first sample for this spline generation
    float curU = 0.0f;
    float latM = 0.0f;
    if (!g_splineLoop.empty()) {
        if (!g_splineSignLocked) {
            float uNeg = 0.0f, dNeg = 0.0f, uPos = 0.0f, dPos = 0.0f;
            const double errNeg = projectOntoSpline(cx, -cyRaw, &uNeg, &dNeg);
            const double errPos = projectOntoSpline(cx, cyRaw, &uPos, &dPos);
            g_splineNegateY = (errNeg <= errPos);
            g_splineSignLocked = true;
            curU = g_splineNegateY ? uNeg : uPos;
            latM = g_splineNegateY ? dNeg : dPos;
        } else {
            projectOntoSpline(cx, g_splineNegateY ? -cyRaw : cyRaw, &curU, &latM);
        }
    }

    // Start lap timer once car rolls off the grid (> 5 km/h)
    mutexLock(&g_ttMutex);
    if (!g_live.timerRunning && speedKph > 5.0f) {
        g_live.timerRunning = true;
        g_lapStartTick = nowTick;
        g_sectorStartSec = 0.0;
        g_currentSector = 0;
        g_lastBinRecorded = -1;
        g_offTrackFrames = 0;
    }

    g_live.speedMph = speedMph;
    g_live.speedKph = speedKph;
    g_live.slipAngleDeg = slipDeg;
    if (liveRacePosNow > 0) g_live.liveRacePos = liveRacePosNow;
    g_live.lapProgress = curU;
    g_live.lateralOffsetM = latM;

    if (g_live.timerRunning) {
        const double elapsedSec =
            static_cast<double>(armTicksToNs(nowTick - g_lapStartTick)) * 1e-9;
        g_live.currentLapSec = elapsedSec;

        // Off-track invalidation ONLY in Solo Time Trial (never in Multi-Car Cup/Endurance
        // where starting grids / Daytona banked ovals exceed 14m width!), and only after
        // 3s launch grace with a valid track spline.
        if (!g_live.isCustomCup && !g_splineLoop.empty() &&
            elapsedSec > 3.0 && latM > 18.0f && speedKph > 20.0f) {
            ++g_offTrackFrames;
            if (g_offTrackFrames >= 18 && g_live.lapValid) {
                g_live.lapValid = false;
                const platform::OverlayLanguage hudLang =
                    platform::effectiveOverlayLanguage(switchPlatformSettings());
                std::snprintf(g_live.lastEventMsg, sizeof(g_live.lastEventMsg), "%s",
                              ttLoc4(hudLang, "冲出赛道：本圈成绩无效", "衝出賽道：本圈成績無效",
                                     "OFF-TRACK: LAP INVALIDATED", "コースオフ：タイム無効"));
                g_live.lastEventFrames = 150;
            }
        } else {
            g_offTrackFrames = 0;
        }

        // Fill 128-bin ghost timing curve for current lap
        int bin = static_cast<int>(curU * kTimeTrialGhostBins);
        if (bin < 0) bin = 0;
        if (bin >= kTimeTrialGhostBins) bin = kTimeTrialGhostBins - 1;
        if (bin > g_lastBinRecorded && bin - g_lastBinRecorded <= 8) {
            for (int b = g_lastBinRecorded + 1; b <= bin; ++b) {
                g_curLapBins[b] = static_cast<float>(elapsedSec);
                g_curLapBinFilled[b] = true;
            }
            g_lastBinRecorded = bin;
        }

        // Live Ghost Delta against PB curve
        if (g_activeRecord.valid && g_activeRecord.bestLapSec > 1.0 &&
            g_activeRecord.ghostBinSec[bin] > 0.05f) {
            const double fbin = static_cast<double>(curU) * kTimeTrialGhostBins;
            const int b0 = bin;
            const int b1 = (bin + 1 < kTimeTrialGhostBins) ? (bin + 1) : bin;
            const double frac = fbin - static_cast<double>(b0);
            const double refT =
                g_activeRecord.ghostBinSec[b0] * (1.0 - frac) +
                g_activeRecord.ghostBinSec[b1] * frac;
            if (refT > 0.05) {
                g_live.hasDelta = true;
                g_live.deltaSec = elapsedSec - refT;
            }
        } else {
            g_live.hasDelta = false;
        }

        // Sector crossings (S1: 1/3, S2: 2/3)
        if (g_hasPrevLapU) {
            if (g_currentSector == 0 && g_prevLapU < 0.3333f && curU >= 0.3333f && curU < 0.55f) {
                g_live.curS1Sec = elapsedSec - g_sectorStartSec;
                g_sectorStartSec = elapsedSec;
                g_currentSector = 1;
                if (g_live.lapValid && (g_live.bestS1Sec <= 0.0 || g_live.curS1Sec < g_live.bestS1Sec)) {
                    g_live.bestS1Sec = g_live.curS1Sec;
                }
            } else if (g_currentSector <= 1 && g_prevLapU < 0.6667f && curU >= 0.6667f && curU < 0.88f) {
                g_live.curS2Sec = elapsedSec - g_sectorStartSec;
                g_sectorStartSec = elapsedSec;
                g_currentSector = 2;
                if (g_live.lapValid && (g_live.bestS2Sec <= 0.0 || g_live.curS2Sec < g_live.bestS2Sec)) {
                    g_live.bestS2Sec = g_live.curS2Sec;
                }
            }

            // Start/Finish crossing detection (sub-frame linear interpolation!)
            if (g_prevLapU > 0.85f && curU < 0.15f && elapsedSec > 10.0) {
                const double span = (1.0 - g_prevLapU) + curU;
                const double alpha = (span > 1e-5) ? ((1.0 - g_prevLapU) / span) : 1.0;
                const double dtFrame = 1.0 / 60.0;
                const double lapTime = elapsedSec - (1.0 - alpha) * dtFrame;

                g_live.curS3Sec = lapTime - g_sectorStartSec;
                g_live.lastLapSec = lapTime;

                if (g_live.lapValid) {
                    ++g_live.validLapsCompleted;
                    if (g_live.bestS3Sec <= 0.0 || g_live.curS3Sec < g_live.bestS3Sec) {
                        g_live.bestS3Sec = g_live.curS3Sec;
                    }
                    const bool isNewPb = (g_live.bestLapSec <= 0.0 || lapTime < g_live.bestLapSec);
                    if (isNewPb) {
                        g_live.bestLapSec = lapTime;
                        TimeTrialRecord rec{};
                        rec.valid = true;
                        buildRecordKey(g_live.trackId, rec.key, sizeof(rec.key));
                        rec.bestLapSec = lapTime;
                        rec.bestS1Sec = g_live.bestS1Sec;
                        rec.bestS2Sec = g_live.bestS2Sec;
                        rec.bestS3Sec = g_live.bestS3Sec;
                        // Fill any missed bins monotonically
                        float prevV = 0.0f;
                        for (int b = 0; b < kTimeTrialGhostBins; ++b) {
                            if (g_curLapBinFilled[b] && g_curLapBins[b] >= prevV) {
                                rec.ghostBinSec[b] = g_curLapBins[b];
                                prevV = g_curLapBins[b];
                            } else {
                                rec.ghostBinSec[b] =
                                    static_cast<float>((static_cast<double>(b) / kTimeTrialGhostBins) * lapTime);
                            }
                        }
                        g_activeRecord = rec;
                        mutexUnlock(&g_ttMutex);
                        upsertRecord(rec);
                        mutexLock(&g_ttMutex);
                        const platform::OverlayLanguage hudLang =
                            platform::effectiveOverlayLanguage(switchPlatformSettings());
                        std::snprintf(g_live.lastEventMsg, sizeof(g_live.lastEventMsg), "%s",
                                      ttLoc4(hudLang, "刷新个人最佳!", "刷新個人最佳!",
                                             "NEW PERSONAL BEST!", "自己ベスト更新!"));
                        g_live.lastEventFrames = 240;
                    } else {
                        const platform::OverlayLanguage hudLang =
                            platform::effectiveOverlayLanguage(switchPlatformSettings());
                        std::snprintf(g_live.lastEventMsg, sizeof(g_live.lastEventMsg),
                                      ttLoc4(hudLang, "第 %d 圈完成", "第 %d 圈完成",
                                             "LAP %d COMPLETE", "%d 周目完了"), g_live.lapNumber);
                        g_live.lastEventFrames = 150;
                    }
                } else {
                    const platform::OverlayLanguage hudLang =
                        platform::effectiveOverlayLanguage(switchPlatformSettings());
                    std::snprintf(g_live.lastEventMsg, sizeof(g_live.lastEventMsg), "%s",
                                  ttLoc4(hudLang, "无效圈 (未保存)", "無效圈 (未儲存)",
                                         "INVALID LAP (NOT SAVED)", "無効ラップ (未保存)"));
                    g_live.lastEventFrames = 150;
                }

                char lapDiag[192];
                std::snprintf(lapDiag, sizeof(lapDiag),
                              "lap=%d time=%.3f valid=%d pb=%.3f s1=%.3f s2=%.3f s3=%.3f",
                              g_live.lapNumber, lapTime, g_live.lapValid ? 1 : 0,
                              g_live.bestLapSec, g_live.curS1Sec, g_live.curS2Sec, g_live.curS3Sec);
                appendGuestBootLine(kTimeTrialLogPath, "timetrial-lap", frame, 0, lapDiag);
                flushGuestBootLog(kTimeTrialLogPath);

                // Reset for next flying lap
                ++g_live.lapNumber;
                g_live.lapValid = true;
                g_live.curS1Sec = 0.0;
                g_live.curS2Sec = 0.0;
                g_live.curS3Sec = 0.0;
                g_lapStartTick = nowTick;
                g_sectorStartSec = 0.0;
                g_currentSector = 0;
                g_lastBinRecorded = -1;
                g_offTrackFrames = 0;
                std::memset(g_curLapBins, 0, sizeof(g_curLapBins));
                std::memset(g_curLapBinFilled, 0, sizeof(g_curLapBinFilled));
            }
        }
    }
    g_prevLapU = curU;
    g_hasPrevLapU = true;
    mutexUnlock(&g_ttMutex);
}

void checkAutoLaunchConfig() {
    if (g_autoCfgChecked) return;
    g_autoCfgChecked = true;
    std::FILE* fp = std::fopen(kTimeTrialAutoConfigPath, "rb");
    if (fp == nullptr) return;
    g_autoCfgPresent = true;
    char line[256];
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == '\0' || *p == '\r' || *p == '\n') continue;
        char* eq = std::strchr(p, '=');
        if (eq == nullptr) continue;
        *eq = '\0';
        const char* val = eq + 1;
        if (std::strstr(p, "auto_launch") != nullptr) {
            g_autoLaunchArmed = (std::atoi(val) != 0);
        } else if (std::strstr(p, "track_id") != nullptr) {
            g_autoLaunchTrackId = std::atoi(val);
        } else if (std::strstr(p, "restart_frame") != nullptr) {
            g_autoRestartFrame = static_cast<unsigned long long>(std::strtoull(val, nullptr, 10));
        } else if (std::strstr(p, "frame") != nullptr) {
            g_autoLaunchFrame = static_cast<unsigned long long>(std::strtoull(val, nullptr, 10));
        } else if (std::strstr(p, "continuous") != nullptr) {
            g_autoLaunchRaceMode = (std::atoi(val) != 0) ? 0 : 1;
        } else if (std::strstr(p, "mode") != nullptr) {
            if (std::strstr(val, "elimination") != nullptr || std::strstr(val, "elim") != nullptr) {
                g_autoLaunchRaceMode = 3;
            } else if (std::strstr(val, "h2h") != nullptr || std::strstr(val, "head") != nullptr) {
                g_autoLaunchRaceMode = 4;
            } else if (std::strstr(val, "endurance") != nullptr || std::strstr(val, "endur") != nullptr) {
                g_autoLaunchRaceMode = 5;
            } else if (std::strstr(val, "speed_record") != nullptr || std::strstr(val, "spdrec") != nullptr) {
                g_autoLaunchRaceMode = 6;
            } else if (std::strstr(val, "autocross") != nullptr || std::strstr(val, "autox") != nullptr) {
                g_autoLaunchRaceMode = 7;
            } else if (std::strstr(val, "speed_snap") != nullptr || std::strstr(val, "spdsnp") != nullptr) {
                g_autoLaunchRaceMode = 8;
            } else if (std::strstr(val, "hunter") != nullptr) {
                g_autoLaunchRaceMode = 9;
            } else if (std::strstr(val, "sandbox") != nullptr || std::strstr(val, "free") != nullptr) {
                g_autoLaunchRaceMode = 10;
            } else if (std::strstr(val, "cup") != nullptr || std::strstr(val, "race") != nullptr) {
                g_autoLaunchRaceMode = 2;
            } else if (std::strstr(val, "tt1") != nullptr || std::strstr(val, "1lap") != nullptr) {
                g_autoLaunchRaceMode = 1;
            } else if (std::strstr(val, "hotlap") != nullptr) {
                g_autoLaunchRaceMode = 0;
            } else {
                const int mv = std::atoi(val);
                if (mv >= 0 && mv < platform::kCustomRaceModeCount) g_autoLaunchRaceMode = mv;
            }
        } else if (std::strstr(p, "drafting") != nullptr || std::strstr(p, "slipstream") != nullptr) {
            g_autoLaunchDrafting = (std::atoi(val) != 0);
        } else if (std::strstr(p, "opp_preset") != nullptr) {
            const int v = std::atoi(val);
            if (v >= 0 && v < platform::kCustomOpponentPresetCount) g_autoLaunchOppPreset = v;
        } else if (std::strstr(p, "opp_ids") != nullptr) {
            size_t n = 0;
            while (val[n] != '\0' && val[n] != '\r' && val[n] != '\n' && n + 1 < sizeof(g_autoLaunchOppIds)) {
                g_autoLaunchOppIds[n] = val[n];
                ++n;
            }
            g_autoLaunchOppIds[n] = '\0';
        } else if (std::strstr(p, "laps") != nullptr) {
            const int v = std::atoi(val);
            if (v >= 1 && v <= 99) g_autoLaunchLaps = v;
        } else if (std::strstr(p, "opponents") != nullptr || std::strstr(p, "ai") != nullptr) {
            const int v = std::atoi(val);
            if (v >= 0 && v <= 21) g_autoLaunchOpponents = v;
        } else if (std::strstr(p, "grid_pos") != nullptr || std::strstr(p, "grid") != nullptr) {
            const int v = std::atoi(val);
            if (v >= 0 && v <= 22) g_autoLaunchGridPos = v;
        }
    }
    std::fclose(fp);
}

// ---------------------------------------------------------------------------
// Sleek Top-Center In-Race Time Trial Telemetry HUD (GLES 2.0 + FreeType)
// ---------------------------------------------------------------------------

constexpr int kHudW = 500;
constexpr int kHudH = 98;

FT_Library g_hudFtLib = nullptr;
FT_Face g_hudFtFace = nullptr;
FT_Face g_hudFtFaceStd = nullptr;
FT_Face g_hudFtFaceTw = nullptr;
FT_Face g_hudFtFaceSc = nullptr;
FT_Face g_hudFtFaceScExt = nullptr;
int g_hudFtFaceSize[5] = {0, 0, 0, 0, 0};
bool g_hudFtSharedOk[5] = {false, false, false, false, false};
bool g_hudFtPlOwned = false;
bool g_hudFtAttempted = false;
GLuint g_hudProg = 0;
GLint g_hudLocTex = -1;
GLuint g_hudTex[2] = {0, 0};
int g_hudTexIdx = 0;
GLuint g_hudVbo = 0;
int g_hudVboW = 0;
int g_hudVboH = 0;
bool g_hudGlAttempted = false;
bool g_hudGlReady = false;
std::vector<uint32_t> g_hudCanvas;
uint64_t g_hudLastPaintTick = 0;
uint64_t g_hudLastDigest = 0;
int g_hudLastGear = -99;
bool g_hudLastReversing = false;
bool g_hudLastManual = false;
bool g_hudLastCompact = false;

// O(1) open-addressed glyph bitmap cache for Time Trial HUD / Manual Shift Pill.
// Eliminates per-repaint FreeType CFF/TTF rasterization (previously 48-73 ms
// every 83 ms on real Switch hardware, dropping HUD repaint cost to < 0.3 ms!).
struct HudGlyphEntry {
    uint64_t key;
    uint32_t poolOffset;
    int16_t left;
    int16_t top;
    uint16_t width;
    uint16_t rows;
    int16_t advance;
    uint8_t valid;
    uint8_t pad;
};
constexpr size_t kHudGlyphTableSize = 512;  // Power of 2
std::vector<HudGlyphEntry> g_hudGlyphTable;
std::vector<uint8_t> g_hudGlyphPool;
size_t g_hudGlyphUsed = 0;

void clearHudGlyphCache() {
    g_hudGlyphTable.clear();
    g_hudGlyphPool.clear();
    g_hudGlyphUsed = 0;
}

bool verifyHudSharedFontFace(FT_Face face, uint32_t probeCp, bool requireCenterInk) {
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
        // U+4E2D ('中') always has a vertical stroke dead-center, whereas a hollow
        // emulator tofu box has empty alpha at the center.
        const uint8_t center =
            bm.buffer[(bm.rows / 2) * pitch + (bm.width / 2)];
        if (center < 48) {
            return false;
        }
    }
    return true;
}

uint32_t hudRgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

void hudFillRect(uint32_t* buf, int x, int y, int w, int h, uint32_t col) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > kHudW ? kHudW : x + w;
    int y1 = y + h > kHudH ? kHudH : y + h;
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = buf + py * kHudW;
        for (int px = x0; px < x1; ++px) row[px] = col;
    }
}

void hudDrawBorder(uint32_t* buf, int x, int y, int w, int h, int t, uint32_t col) {
    hudFillRect(buf, x, y, w, t, col);
    hudFillRect(buf, x, y + h - t, w, t, col);
    hudFillRect(buf, x, y, t, h, col);
    hudFillRect(buf, x + w - t, y, t, h, col);
}

bool ensureHudFont() {
    if (g_hudFtFace != nullptr || g_hudFtFaceStd != nullptr ||
        g_hudFtFaceTw != nullptr || g_hudFtFaceSc != nullptr ||
        g_hudFtFaceScExt != nullptr) {
        return true;
    }
    if (g_hudFtAttempted) return false;
    g_hudFtAttempted = true;
    if (FT_Init_FreeType(&g_hudFtLib) != 0) {
        g_hudFtLib = nullptr;
        return false;
    }

    static constexpr const char* kFontCandidates[] = {
        "sdmc:/switch/rr3-native-rehost/ui/NotoSansCJKsc-RR3Bootstrap.otf",
        "romfs:/ui/NotoSansCJKsc-RR3Bootstrap.otf",
        "romfs:/fonts/NotoSansSC-Regular.ttf",
        "romfs:/fonts/NotoSansCJK-Regular.ttc",
        "sdmc:/switch/rr3-native-rehost/fonts/NotoSansSC-Regular.ttf",
    };
    for (const char* p : kFontCandidates) {
        if (FT_New_Face(g_hudFtLib, p, 0, &g_hudFtFace) == 0 && g_hudFtFace != nullptr) {
            break;
        }
        g_hudFtFace = nullptr;
    }
    if (R_SUCCEEDED(plInitialize(PlServiceType_User))) {
        g_hudFtPlOwned = true;
        auto loadShared = [&](PlSharedFontType type, FT_Face* outFace) {
            PlFontData fontData{};
            if (R_SUCCEEDED(plGetSharedFontByType(&fontData, type)) &&
                fontData.address != nullptr && fontData.size > 0) {
                FT_Face face = nullptr;
                if (FT_New_Memory_Face(
                        g_hudFtLib,
                        static_cast<const FT_Byte*>(fontData.address),
                        static_cast<FT_Long>(fontData.size), 0, &face) == 0 &&
                    face != nullptr) {
                    *outFace = face;
                }
            }
        };
        loadShared(PlSharedFontType_Standard, &g_hudFtFaceStd);
        loadShared(PlSharedFontType_ChineseTraditional, &g_hudFtFaceTw);
        loadShared(PlSharedFontType_ChineseSimplified, &g_hudFtFaceSc);
        loadShared(PlSharedFontType_ExtChineseSimplified, &g_hudFtFaceScExt);
    }
    g_hudFtSharedOk[0] = (g_hudFtFace != nullptr);
    g_hudFtSharedOk[1] = verifyHudSharedFontFace(g_hudFtFaceStd, 0x0041u, false);
    g_hudFtSharedOk[2] = verifyHudSharedFontFace(g_hudFtFaceTw, 0x4E2Du, true);
    g_hudFtSharedOk[3] = verifyHudSharedFontFace(g_hudFtFaceSc, 0x4E2Du, true);
    g_hudFtSharedOk[4] = verifyHudSharedFontFace(g_hudFtFaceScExt, 0x3400u, false);
    for (int i = 0; i < 5; ++i) g_hudFtFaceSize[i] = 0;
    {
        char diag[160];
        std::snprintf(diag, sizeof(diag),
                      "otf=%d ram_std=%d ram_tw=%d ram_sc=%d ram_scext=%d",
                      g_hudFtSharedOk[0] ? 1 : 0, g_hudFtSharedOk[1] ? 1 : 0,
                      g_hudFtSharedOk[2] ? 1 : 0, g_hudFtSharedOk[3] ? 1 : 0,
                      g_hudFtSharedOk[4] ? 1 : 0);
        appendGuestBootLine(kTimeTrialLogPath, "hud-font-init", 0, 0, diag);
    }
    return (g_hudFtFace != nullptr || g_hudFtFaceStd != nullptr ||
            g_hudFtFaceTw != nullptr || g_hudFtFaceSc != nullptr ||
            g_hudFtFaceScExt != nullptr);
}

FT_Face hudFaceBySlot(int slot) {
    switch (slot) {
        case 0: return g_hudFtFace;
        case 1: return g_hudFtFaceStd;
        case 2: return g_hudFtFaceTw;
        case 3: return g_hudFtFaceSc;
        case 4: return g_hudFtFaceScExt;
        default: return nullptr;
    }
}

FT_Face pickHudFace(uint32_t cp, int pxSize, platform::OverlayLanguage lang, FT_UInt* outGi) {
    // Prefer verified in-RAM Switch OS shared TrueType fonts (zero RomFS seeks,
    // ~15x faster than file-backed 16.4 MB CFF Noto OTF on real Switch) and fall
    // back seamlessly to slot 0 (full 44,810-glyph Noto OTF) on missing glyphs
    // or emulator stub shared fonts.
    int order[5] = {3, 1, 0, 4, 2};
    if (cp < 0x80u) {
        order[0] = 1; order[1] = 3; order[2] = 0; order[3] = 2; order[4] = 4;
    } else if (lang == platform::OverlayLanguage::ZhHant) {
        order[0] = 2; order[1] = 1; order[2] = 0; order[3] = 3; order[4] = 4;
    } else if (lang == platform::OverlayLanguage::Ja) {
        order[0] = 1; order[1] = 2; order[2] = 0; order[3] = 3; order[4] = 4;
    } else if (lang == platform::OverlayLanguage::En) {
        order[0] = 1; order[1] = 3; order[2] = 0; order[3] = 2; order[4] = 4;
    } else {
        order[0] = 3; order[1] = 4; order[2] = 1; order[3] = 0; order[4] = 2;
    }
    FT_Face fb = nullptr;
    int fbSlot = -1;
    for (int i = 0; i < 5; ++i) {
        const int slot = order[i];
        if (slot != 0 && !g_hudFtSharedOk[slot]) continue;
        FT_Face f = hudFaceBySlot(slot);
        if (f == nullptr) continue;
        if (fb == nullptr) { fb = f; fbSlot = slot; }
        const FT_UInt gi = FT_Get_Char_Index(f, cp);
        if (gi != 0) {
            if (g_hudFtFaceSize[slot] != pxSize) {
                FT_Set_Pixel_Sizes(f, 0, static_cast<FT_UInt>(pxSize));
                g_hudFtFaceSize[slot] = pxSize;
            }
            if (outGi != nullptr) *outGi = gi;
            return f;
        }
    }
    if (fb != nullptr) {
        if (g_hudFtFaceSize[fbSlot] != pxSize) {
            FT_Set_Pixel_Sizes(fb, 0, static_cast<FT_UInt>(pxSize));
            g_hudFtFaceSize[fbSlot] = pxSize;
        }
        if (outGi != nullptr) *outGi = FT_Get_Char_Index(fb, cp);
    }
    return fb;
}

uint32_t decodeUtf8(const char*& p) {
    const uint8_t c0 = static_cast<uint8_t>(*p);
    if (c0 == 0) return 0;
    if (c0 < 0x80) { ++p; return c0; }
    if ((c0 & 0xE0) == 0xC0 && p[1]) {
        uint32_t cp = ((c0 & 0x1F) << 6) | (static_cast<uint8_t>(p[1]) & 0x3F);
        p += 2; return cp;
    }
    if ((c0 & 0xF0) == 0xE0 && p[1] && p[2]) {
        uint32_t cp = ((c0 & 0x0F) << 12) | ((static_cast<uint8_t>(p[1]) & 0x3F) << 6) |
                      (static_cast<uint8_t>(p[2]) & 0x3F);
        p += 3; return cp;
    }
    ++p;
    return '?';
}

const HudGlyphEntry* lookupOrRasterizeHudGlyph(uint32_t cp, int pxSize,
                                               platform::OverlayLanguage lang) {
    if (g_hudGlyphTable.empty()) {
        g_hudGlyphTable.assign(kHudGlyphTableSize, HudGlyphEntry{});
        g_hudGlyphPool.reserve(128 * 1024);
    }
    if (g_hudGlyphUsed >= (kHudGlyphTableSize * 3) / 4 ||
        g_hudGlyphPool.size() > 512 * 1024) {
        clearHudGlyphCache();
        g_hudGlyphTable.assign(kHudGlyphTableSize, HudGlyphEntry{});
    }
    const uint64_t langKey = (cp < 0x80u) ? 0ULL : static_cast<uint64_t>(lang);
    const uint64_t key = (langKey << 48) |
                         (static_cast<uint64_t>(pxSize & 0xFF) << 32) |
                         static_cast<uint64_t>(cp);
    constexpr size_t kMask = kHudGlyphTableSize - 1;
    size_t idx = static_cast<size_t>((key * 11400714819323198485ULL) >> 55) & kMask;
    for (size_t probe = 0; probe < kHudGlyphTableSize; ++probe) {
        HudGlyphEntry& e = g_hudGlyphTable[idx];
        if (!e.valid) {
            FT_UInt gi = 0;
            FT_Face f = pickHudFace(cp, pxSize, lang, &gi);
            if (f == nullptr || FT_Load_Glyph(f, gi, FT_LOAD_RENDER) != 0) {
                return nullptr;
            }
            const FT_GlyphSlot g = f->glyph;
            const FT_Bitmap& bm = g->bitmap;
            e.key = key;
            e.left = static_cast<int16_t>(g->bitmap_left);
            e.top = static_cast<int16_t>(g->bitmap_top);
            e.width = static_cast<uint16_t>(bm.width);
            e.rows = static_cast<uint16_t>(bm.rows);
            e.advance = static_cast<int16_t>(g->advance.x >> 6);
            e.poolOffset = static_cast<uint32_t>(g_hudGlyphPool.size());
            const size_t bytes = static_cast<size_t>(bm.width) * bm.rows;
            if (bytes > 0 && bm.buffer != nullptr) {
                const int pitch = bm.pitch >= 0 ? bm.pitch : -bm.pitch;
                const size_t oldSize = g_hudGlyphPool.size();
                g_hudGlyphPool.resize(oldSize + bytes);
                uint8_t* dst = g_hudGlyphPool.data() + oldSize;
                for (unsigned r = 0; r < bm.rows; ++r) {
                    std::memcpy(dst + static_cast<size_t>(r) * bm.width,
                                bm.buffer + static_cast<size_t>(r) * pitch,
                                bm.width);
                }
            }
            e.valid = 1;
            ++g_hudGlyphUsed;
            return &e;
        }
        if (e.key == key) {
            return &e;
        }
        idx = (idx + 1) & kMask;
    }
    return nullptr;
}

int hudMeasureText(const char* s, int pxSize) {
    if (!ensureHudFont() || s == nullptr) return 0;
    const platform::OverlayLanguage lang =
        platform::effectiveOverlayLanguage(switchPlatformSettings());
    int w = 0;
    const char* p = s;
    while (*p != '\0') {
        const uint32_t cp = decodeUtf8(p);
        const HudGlyphEntry* ge = lookupOrRasterizeHudGlyph(cp, pxSize, lang);
        if (ge != nullptr) {
            w += ge->advance;
        }
    }
    return w;
}

void hudDrawText(uint32_t* buf, int x, int topY, const char* s, int pxSize, uint32_t color) {
    if (!ensureHudFont() || s == nullptr) return;
    const platform::OverlayLanguage lang =
        platform::effectiveOverlayLanguage(switchPlatformSettings());
    const int baseline = topY + static_cast<int>(pxSize * 0.82f);
    const uint32_t cr = color & 0xFFu;
    const uint32_t cg = (color >> 8) & 0xFFu;
    const uint32_t cb = (color >> 16) & 0xFFu;

    int penX = x;
    const char* p = s;
    while (*p != '\0') {
        const uint32_t cp = decodeUtf8(p);
        const HudGlyphEntry* ge = lookupOrRasterizeHudGlyph(cp, pxSize, lang);
        if (ge == nullptr) continue;
        const int gx = penX + ge->left;
        const int gy = baseline - ge->top;
        const int bw = static_cast<int>(ge->width);
        const int bh = static_cast<int>(ge->rows);
        if (bw > 0 && bh > 0) {
            const int rStart = gy < 0 ? -gy : 0;
            const int rEnd = (gy + bh > kHudH) ? (kHudH - gy) : bh;
            const int cStart = gx < 0 ? -gx : 0;
            const int cEnd = (gx + bw > kHudW) ? (kHudW - gx) : bw;
            if (rStart < rEnd && cStart < cEnd) {
                const uint8_t* poolBase = g_hudGlyphPool.data() + ge->poolOffset;
                for (int row = rStart; row < rEnd; ++row) {
                    const uint8_t* src = poolBase + static_cast<size_t>(row) * bw;
                    uint32_t* dst = buf + static_cast<size_t>(gy + row) * kHudW + gx;
                    for (int col = cStart; col < cEnd; ++col) {
                        const uint32_t a = src[col];
                        if (a == 0u) continue;
                        if (a >= 255u) {
                            dst[col] = (color & 0x00FFFFFFu) | 0xFF000000u;
                            continue;
                        }
                        const uint32_t bg = dst[col];
                        const uint32_t br = bg & 0xFFu;
                        const uint32_t bgc = (bg >> 8) & 0xFFu;
                        const uint32_t bb = (bg >> 16) & 0xFFu;
                        const uint32_t ba = (bg >> 24) & 0xFFu;
                        const uint32_t inv = 255u - a;
                        const uint32_t nr = (cr * a + br * inv + 128u) >> 8;
                        const uint32_t ng = (cg * a + bgc * inv + 128u) >> 8;
                        const uint32_t nb = (cb * a + bb * inv + 128u) >> 8;
                        const uint32_t na = ba + (((255u - ba) * a + 128u) >> 8);
                        dst[col] = hudRgba(
                            static_cast<uint8_t>(nr > 255u ? 255u : nr),
                            static_cast<uint8_t>(ng > 255u ? 255u : ng),
                            static_cast<uint8_t>(nb > 255u ? 255u : nb),
                            static_cast<uint8_t>(na > 255u ? 255u : na));
                    }
                }
            }
        }
        penX += ge->advance;
    }
}

uint64_t computeHudVisualDigest(const TimeTrialLiveState& st,
                                bool compactManualOnly,
                                const platform::SwitchSettings& s) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    const int langIdx = static_cast<int>(platform::effectiveOverlayLanguage(s));
    mix(static_cast<uint64_t>(compactManualOnly ? 1 : 0));
    mix(static_cast<uint64_t>(langIdx));
    mix(static_cast<uint64_t>(s.manualTransmission ? 1 : 0));
    mix(static_cast<uint64_t>(s.keyDownshift));
    mix(static_cast<uint64_t>(s.keyUpshift));
    mix(static_cast<uint64_t>(st.liveGear + 16));
    mix(static_cast<uint64_t>(st.liveReversing ? 1 : 0));
    mix(static_cast<uint64_t>(st.liveNumGears));
    mix(static_cast<uint64_t>(st.useKilometerUnits ? 1 : 0));
    const float dispSpd = (st.speedKph < 1.5f)
                              ? 0.0f
                              : (st.useKilometerUnits ? st.speedKph : st.speedMph);
    mix(static_cast<uint64_t>(std::llround(dispSpd)));
    const int rpmPx = static_cast<int>(
        (st.liveRpmFrac < 0.0f ? 0.0f : (st.liveRpmFrac > 1.0f ? 1.0f : st.liveRpmFrac)) *
        232.0f);
    mix(static_cast<uint64_t>(rpmPx));
    if (!compactManualOnly) {
        mix(static_cast<uint64_t>(st.trackId));
        mix(static_cast<uint64_t>(st.raceMode));
        mix(static_cast<uint64_t>(st.lapNumber));
        mix(static_cast<uint64_t>(st.totalLaps));
        mix(static_cast<uint64_t>(st.liveRacePos));
        mix(static_cast<uint64_t>(st.lapValid ? 1 : 0));
        mix(static_cast<uint64_t>(st.timerRunning ? 1 : 0));
        mix(static_cast<uint64_t>(st.numOpponents));
        mix(static_cast<uint64_t>(st.startingGridPos));
        mix(static_cast<uint64_t>(std::llround(st.currentLapSec * 100.0)));
        mix(static_cast<uint64_t>(std::llround(st.bestLapSec * 1000.0)));
        mix(static_cast<uint64_t>(std::llround(st.lastLapSec * 1000.0)));
        mix(static_cast<uint64_t>(std::llround(st.deltaSec * 100.0)));
        mix(static_cast<uint64_t>(st.hasDelta ? 1 : 0));
        mix(static_cast<uint64_t>(std::llround(st.curS1Sec * 10.0)));
        mix(static_cast<uint64_t>(std::llround(st.curS2Sec * 10.0)));
        mix(static_cast<uint64_t>(std::llround(st.curS3Sec * 10.0)));
        mix(static_cast<uint64_t>(std::llround(st.lapProgress * 100.0f)));
        mix(static_cast<uint64_t>(st.lastEventFrames > 0 ? 1 : 0));
        mix(static_cast<uint64_t>(static_cast<uint8_t>(st.lastEventMsg[0])));
        const InstalledModInfo* tm = modManagerActiveTrack();
        mix(reinterpret_cast<uintptr_t>(tm));
    }
    return h == 0ULL ? 1ULL : h;
}

void formatLapTime(double sec, char* out, size_t outSize) {
    if (sec <= 0.0001) {
        std::snprintf(out, outSize, "--:--.---");
        return;
    }
    const int totalMs = static_cast<int>(std::llround(sec * 1000.0));
    const int mins = totalMs / 60000;
    const int secs = (totalMs % 60000) / 1000;
    const int ms = totalMs % 1000;
    std::snprintf(out, outSize, "%02d:%02d.%03d", mins, secs, ms);
}

void formatGearText(const TimeTrialLiveState& st, char* out, size_t cap) {
    if (out == nullptr || cap == 0) return;
    if (st.liveReversing) {
        std::snprintf(out, cap, "R");
    } else if (st.liveGear < 0) {
        std::snprintf(out, cap, "N");
    } else if (st.liveNumGears == 1) {
        std::snprintf(out, cap, "EV");
    } else {
        std::snprintf(out, cap, "%d", st.liveGear + 1);
    }
}

void paintHudCanvas(const TimeTrialLiveState& st, bool compactManualOnly) {
    const platform::SwitchSettings& s = switchPlatformSettings();
    const platform::OverlayLanguage hudLang =
        platform::effectiveOverlayLanguage(s);
    const uint32_t white = hudRgba(245, 248, 255, 255);
    const uint32_t dim = hudRgba(165, 180, 205, 255);
    const uint32_t gold = hudRgba(255, 212, 72, 255);
    const uint32_t green = hudRgba(82, 238, 132, 255);
    const uint32_t red = hudRgba(255, 96, 96, 255);
    const uint32_t cyan = hudRgba(96, 216, 255, 255);

    if (compactManualOnly) {
        // Case B: Sleek centered Manual Shift Pill for Stock / Career races (transparent outside x=126..374, y=2..56)
        g_hudCanvas.assign(static_cast<size_t>(kHudW) * kHudH, hudRgba(0, 0, 0, 0));
        uint32_t* buf = g_hudCanvas.data();

        const float rpmFrac = st.liveRpmFrac < 0.0f ? 0.0f : (st.liveRpmFrac > 1.0f ? 1.0f : st.liveRpmFrac);
        const uint32_t rpmCol = (rpmFrac >= 0.90f) ? red : ((rpmFrac >= 0.75f) ? gold : cyan);
        const uint32_t borderCol = st.liveReversing ? red : ((rpmFrac >= 0.90f) ? red : ((rpmFrac >= 0.75f) ? gold : cyan));

        hudFillRect(buf, 126, 2, 248, 54, hudRgba(10, 14, 22, 218));
        hudDrawBorder(buf, 126, 2, 248, 54, 2, borderCol);

        // Gear readout box (left)
        hudFillRect(buf, 134, 8, 52, 36, hudRgba(20, 28, 44, 240));
        hudDrawBorder(buf, 134, 8, 52, 36, 1, borderCol);
        char gTxt[8]{};
        formatGearText(st, gTxt, sizeof(gTxt));
        const uint32_t gCol = st.liveReversing ? red
                              : (st.liveGear < 0 ? cyan
                              : (st.liveNumGears == 1 ? cyan
                              : ((rpmFrac >= 0.90f) ? red : gold)));
        const int gPx = (std::strlen(gTxt) > 1) ? 24 : 30;
        const int gW = hudMeasureText(gTxt, gPx);
        hudDrawText(buf, 134 + (52 - gW) / 2, 8 + (36 - gPx) / 2 - 1, gTxt, gPx, gCol);

        // Mode + speed (upper right) synced with RR3 bKilometerUnits
        const float dispSpd = (st.speedKph < 1.5f)
                                  ? 0.0f
                                  : (st.useKilometerUnits ? st.speedKph : st.speedMph);
        const char* spdUnit = st.useKilometerUnits ? "km/h" : "mph";
        char topLine[48]{};
        std::snprintf(topLine, sizeof(topLine), "%s  %3.0f %s",
                      ttLoc4(hudLang, "手动", "手動", "MANUAL", "MT"),
                      dispSpd, spdUnit);
        hudDrawText(buf, 196, 8, topLine, 15, white);

        // Custom key hints (lower right)
        char keyLine[64]{};
        std::snprintf(keyLine, sizeof(keyLine), "[%s]-  [%s]+",
                      platform::switchBindButtonDisplayName(s.keyDownshift, hudLang),
                      platform::switchBindButtonDisplayName(s.keyUpshift, hudLang));
        hudDrawText(buf, 196, 27, keyLine, 13, dim);

        // RPM shift bar (bottom of pill)
        const int barX = 134;
        const int barY = 47;
        const int barW = 232;
        const int barH = 6;
        hudFillRect(buf, barX, barY, barW, barH, hudRgba(28, 36, 52, 235));
        const int fillW = static_cast<int>(rpmFrac * barW);
        if (fillW > 0) {
            hudFillRect(buf, barX, barY, fillW, barH, rpmCol);
        }
        return;
    }

    g_hudCanvas.assign(static_cast<size_t>(kHudW) * kHudH, hudRgba(10, 14, 22, 218));
    uint32_t* buf = g_hudCanvas.data();

    const uint32_t borderCol = st.lapValid ? hudRgba(80, 200, 255, 240) : hudRgba(255, 90, 90, 245);

    hudDrawBorder(buf, 0, 0, kHudW, kHudH, 2, borderCol);
    hudFillRect(buf, 2, 2, kHudW - 4, 24, hudRgba(18, 28, 46, 238));

    // Top Header: Mode | Track Name | LAP # | VALID/GRID | PB
    // UTF-8 safe truncation so CJK track names (e.g. "洛杉矶峡谷") never get sliced mid-rune!
    auto copyUtf8MaxCols = [](const char* src, char* dst, size_t dstCap, int maxCols) {
        if (dst == nullptr || dstCap == 0) return;
        size_t o = 0;
        int cols = 0;
        const auto* p = reinterpret_cast<const uint8_t*>(src != nullptr ? src : "");
        while (*p != 0 && o + 1 < dstCap) {
            size_t clen = 1;
            int cwidth = 1;
            if ((*p & 0x80u) == 0) {
                clen = 1; cwidth = 1;
            } else if ((*p & 0xE0u) == 0xC0u) {
                clen = 2; cwidth = 1;
            } else if ((*p & 0xF0u) == 0xE0u) {
                clen = 3; cwidth = 2;
            } else if ((*p & 0xF8u) == 0xF0u) {
                clen = 4; cwidth = 2;
            }
            bool valid = true;
            for (size_t k = 1; k < clen; ++k) {
                if ((p[k] & 0xC0u) != 0x80u) { valid = false; break; }
            }
            if (!valid) { ++p; continue; }
            if (cols + cwidth > maxCols || o + clen >= dstCap) break;
            for (size_t k = 0; k < clen; ++k) dst[o++] = static_cast<char>(p[k]);
            p += clen;
            cols += cwidth;
        }
        dst[o] = '\0';
        // If truncated mid-parenthetical (e.g. "桑当赛道 (经典)" -> "桑当赛道 ("), strip
        // any unclosed '(' / '（' fragment so HUD never renders dangling "(第1圈"!
        if (*p != 0) {
            int depthAscii = 0;
            size_t openPos = o;
            for (size_t i = 0; i < o; ++i) {
                if (dst[i] == '(') {
                    if (depthAscii == 0) openPos = i;
                    ++depthAscii;
                } else if (dst[i] == ')') {
                    if (depthAscii > 0) --depthAscii;
                    if (depthAscii == 0) openPos = o;
                }
            }
            if (depthAscii > 0 && openPos < o) {
                o = openPos;
            }
            // Trim trailing spaces / dashes / stray opening punctuation
            while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '-' || dst[o - 1] == '(')) {
                --o;
            }
            dst[o] = '\0';
        }
    };
    const int hudLangIdx = static_cast<int>(hudLang);
    char liveTrackResolved[112]{};
    const InstalledModInfo* activeTrkMod = modManagerActiveTrack();
    if (activeTrkMod != nullptr && activeTrkMod->donorTrackId == st.trackId) {
        std::snprintf(liveTrackResolved, sizeof(liveTrackResolved), "%s",
                      localizedModTrackName(activeTrkMod->id, activeTrkMod->name, hudLangIdx));
    } else {
        const int ti = timeTrialFindTrackIndex(st.trackId);
        if (ti >= 0) {
            formatLocalizedStockTrackName(g_tracks[ti].rawVenue, g_tracks[ti].rawVariant,
                                          g_tracks[ti].name, hudLangIdx,
                                          liveTrackResolved, sizeof(liveTrackResolved));
        } else {
            const char* cn = lookupCuratedTrackName(st.trackId);
            if (cn != nullptr) {
                formatLocalizedStockTrackName("", "", cn, hudLangIdx,
                                              liveTrackResolved, sizeof(liveTrackResolved));
            } else if (st.trackLabel[0] != '\0' && std::strcmp(st.trackLabel, "Time Trial") != 0) {
                std::snprintf(liveTrackResolved, sizeof(liveTrackResolved), "%s", st.trackLabel);
            } else {
                std::snprintf(liveTrackResolved, sizeof(liveTrackResolved),
                              ttLoc4(hudLang, "赛道 #%d", "賽道 #%d", "Track #%d", "コース #%d"),
                              st.trackId);
            }
        }
    }
    char shortTrack[64]{};
    copyUtf8MaxCols(liveTrackResolved, shortTrack, sizeof(shortTrack), 16);
    char hdrLeft[96];
    const char* mtag = customRaceModeShortTag(st.raceMode);
    if (st.isCustomCup) {
        std::snprintf(hdrLeft, sizeof(hdrLeft),
                      ttLoc4(hudLang, "%s | %s %d/%d圈", "%s | %s %d/%d圈",
                             "%s | %s L%d/%d", "%s | %s %d/%d周"),
                      mtag, shortTrack, st.lapNumber, st.totalLaps);
        hudDrawText(buf, 10, 4, hdrLeft, 14, gold);

        const int showPos = (st.liveRacePos > 0) ? st.liveRacePos : st.startingGridPos;
        char gridTag[36];
        std::snprintf(gridTag, sizeof(gridTag), "P%d/%d%s",
                      showPos, st.numOpponents + 1,
                      st.draftingEnabled ? ttLoc4(hudLang, " 尾流", " 尾流", " DRF", " 気流") : "");
        hudDrawText(buf, 276, 4, gridTag, 14, cyan);
    } else {
        std::snprintf(hdrLeft, sizeof(hdrLeft),
                      ttLoc4(hudLang, "%s | %s 第%d圈", "%s | %s 第%d圈",
                             "%s | %s L%d", "%s | %s %d周目"),
                      mtag, shortTrack, st.lapNumber);
        hudDrawText(buf, 10, 4, hdrLeft, 14, cyan);

        const char* validTag = st.lapValid
            ? ttLoc4(hudLang, "有效", "有效", "VALID", "有効")
            : ttLoc4(hudLang, "无效", "無效", "INVALID", "無効");
        hudDrawText(buf, 280, 4, validTag, 14, st.lapValid ? green : red);
    }

    char pbBuf[32];
    formatLapTime(st.bestLapSec, pbBuf, sizeof(pbBuf));
    char pbFull[48];
    std::snprintf(pbFull, sizeof(pbFull),
                  ttLoc4(hudLang, "最佳 %s", "最佳 %s", "PB %s", "自己ベスト %s"), pbBuf);
    const int pbW = hudMeasureText(pbFull, 14);
    hudDrawText(buf, kHudW - pbW - 10, 4, pbFull, 14, gold);

    // Middle Row: Big Current Lap Time + Ghost Delta + Delta Bar
    char curBuf[32];
    formatLapTime(st.currentLapSec, curBuf, sizeof(curBuf));
    hudDrawText(buf, 14, 30, curBuf, 30, (st.isCustomCup || st.lapValid) ? white : red);

    // Ghost Delta readout & bar (right side)
    if (!st.isCustomCup && st.hasDelta) {
        char dBuf[32];
        std::snprintf(dBuf, sizeof(dBuf), "%+.3fs", st.deltaSec);
        const uint32_t dCol = (st.deltaSec <= 0.0) ? green : red;
        const int dw = hudMeasureText(dBuf, 24);
        hudDrawText(buf, kHudW - dw - 14, 29, dBuf, 24, dCol);

        // Delta bar: center at x=365, half-width=110px (+/- 3.0s full scale)
        const int barX = 250;
        const int barY = 58;
        const int barW = 236;
        const int barH = 7;
        hudFillRect(buf, barX, barY, barW, barH, hudRgba(28, 36, 52, 230));
        const int mid = barX + barW / 2;
        double norm = -st.deltaSec / 3.0;  // +norm = ahead (right/green), -norm = behind (left/red)
        if (norm < -1.0) norm = -1.0;
        if (norm > 1.0) norm = 1.0;
        const int fillW = static_cast<int>(std::fabs(norm) * (barW / 2));
        if (norm >= 0.0) {
            hudFillRect(buf, mid, barY, fillW, barH, green);
        } else {
            hudFillRect(buf, mid - fillW, barY, fillW, barH, red);
        }
        hudFillRect(buf, mid - 1, barY - 1, 2, barH + 2, white);
    } else if (st.lastEventFrames > 0 && st.lastEventMsg[0] != '\0') {
        const int ew = hudMeasureText(st.lastEventMsg, 15);
        hudDrawText(buf, kHudW - ew - 14, 38, st.lastEventMsg, 15, gold);
    } else if (st.isCustomCup) {
        char raceHint[48];
        std::snprintf(raceHint, sizeof(raceHint),
                      ttLoc4(hudLang, "%d AI · 发车 P%d/%d", "%d AI · 起跑 P%d/%d",
                             "%d AI · START P%d/%d", "AI %d台 · P%d/%d"),
                      st.numOpponents, st.startingGridPos, st.numOpponents + 1);
        const int hw = hudMeasureText(raceHint, 15);
        hudDrawText(buf, kHudW - hw - 14, 38, raceHint, 15, cyan);
    } else {
        const char* hint = st.timerRunning
            ? ttLoc4(hudLang, "正在建立基准圈...", "正在建立基準圈...",
                     "SETTING REFERENCE LAP...", "基準ラップ計測中...")
            : ttLoc4(hudLang, "出发！单人刷圈", "出發！單人刷圈",
                     "GO! SOLO HOTLAP", "スタート！ソロ計測");
        const int hw = hudMeasureText(hint, 14);
        hudDrawText(buf, kHudW - hw - 14, 38, hint, 14, dim);
    }

    // Bottom Strip: S1 / S2 / S3 splits + Speed km/h
    hudFillRect(buf, 2, 71, kHudW - 4, 25, hudRgba(14, 20, 32, 235));
    char secBuf[96];
    auto fmtS = [](double v, char* dst, size_t sz) {
        if (v <= 0.001) std::snprintf(dst, sz, "--.-");
        else std::snprintf(dst, sz, "%.2f", v);
    };
    char s1[16], s2[16], s3[16];
    fmtS(st.curS1Sec > 0.0 ? st.curS1Sec : st.bestS1Sec, s1, sizeof(s1));
    fmtS(st.curS2Sec > 0.0 ? st.curS2Sec : st.bestS2Sec, s2, sizeof(s2));
    fmtS(st.curS3Sec > 0.0 ? st.curS3Sec : st.bestS3Sec, s3, sizeof(s3));
    const float dispSpd = (st.speedKph < 1.5f)
                              ? 0.0f
                              : (st.useKilometerUnits ? st.speedKph : st.speedMph);
    const char* spdUnit = st.useKilometerUnits ? "km/h" : "mph";
    std::snprintf(secBuf, sizeof(secBuf), "S1 %s  S2 %s  S3 %s  %3.0f %s",
                  s1, s2, s3, dispSpd, spdUnit);
    const bool showGearBadge = s.manualTransmission && st.hasLiveGearbox;
    hudDrawText(buf, showGearBadge ? 8 : 10, 75, secBuf, showGearBadge ? 13 : 14, white);

    if (showGearBadge) {
        const float rpmFrac = st.liveRpmFrac < 0.0f ? 0.0f : (st.liveRpmFrac > 1.0f ? 1.0f : st.liveRpmFrac);
        const uint32_t rpmCol = (rpmFrac >= 0.90f) ? red : ((rpmFrac >= 0.75f) ? gold : cyan);
        char gRaw[8]{};
        formatGearText(st, gRaw, sizeof(gRaw));
        char gBadge[12]{};
        if (st.liveReversing || st.liveGear < 0 || st.liveNumGears == 1) {
            std::snprintf(gBadge, sizeof(gBadge), "%s", gRaw);
        } else {
            std::snprintf(gBadge, sizeof(gBadge), "M%s", gRaw);
        }
        const int bx = 322;
        const int by = 73;
        const int bw = 44;
        const int bh = 21;
        hudFillRect(buf, bx, by, bw, bh, hudRgba(24, 34, 52, 240));
        hudDrawBorder(buf, bx, by, bw, bh, 1, rpmCol);
        const uint32_t gCol = st.liveReversing ? red : (st.liveGear < 0 ? cyan : ((rpmFrac >= 0.90f) ? red : gold));
        const int gw = hudMeasureText(gBadge, 14);
        hudDrawText(buf, bx + (bw - gw) / 2, by + 2, gBadge, 14, gCol);

        const int rx = 370;
        const int ry = 79;
        const int rw = 70;
        const int rh = 9;
        hudFillRect(buf, rx, ry, rw, rh, hudRgba(28, 36, 52, 235));
        const int rFill = static_cast<int>(rpmFrac * rw);
        if (rFill > 0) {
            hudFillRect(buf, rx, ry, rFill, rh, rpmCol);
        }
    }

    const char* menuHint = "L+R+-";
    const int mw = hudMeasureText(menuHint, 13);
    hudDrawText(buf, kHudW - mw - 8, 76, menuHint, 13, dim);
}

bool ensureHudGl() {
    if (g_hudGlReady) return true;
    if (g_hudGlAttempted) return false;
    g_hudGlAttempted = true;

    static constexpr const char* kVs =
        "#version 100\n"
        "attribute vec2 a_pos;\n"
        "attribute vec2 a_uv;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "  v_uv = a_uv;\n"
        "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "}\n";
    static constexpr const char* kFs =
        "#version 100\n"
        "precision mediump float;\n"
        "varying vec2 v_uv;\n"
        "uniform sampler2D u_tex;\n"
        "void main() {\n"
        "  gl_FragColor = texture2D(u_tex, v_uv);\n"
        "}\n";

    auto compile = [](GLenum type, const char* src) -> GLuint {
        GLuint sh = glCreateShader(type);
        if (!sh) return 0;
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) { glDeleteShader(sh); return 0; }
        return sh;
    };

    GLuint vs = compile(GL_VERTEX_SHADER, kVs);
    GLuint fs = compile(GL_FRAGMENT_SHADER, kFs);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }
    g_hudProg = glCreateProgram();
    glAttachShader(g_hudProg, vs);
    glAttachShader(g_hudProg, fs);
    glBindAttribLocation(g_hudProg, 0, "a_pos");
    glBindAttribLocation(g_hudProg, 1, "a_uv");
    glLinkProgram(g_hudProg);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(g_hudProg, GL_LINK_STATUS, &linked);
    if (!linked) {
        glDeleteProgram(g_hudProg);
        g_hudProg = 0;
        return false;
    }

    g_hudLocTex = glGetUniformLocation(g_hudProg, "u_tex");
    glGenTextures(2, g_hudTex);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, g_hudTex[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kHudW, kHudH, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
    }
    g_hudTexIdx = 0;
    glGenBuffers(1, &g_hudVbo);
    g_hudVboW = 0;
    g_hudVboH = 0;
    g_hudGlReady = true;
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void timeTrialRefreshTrackCatalog() {
    mutexLock(&g_ttMutex);
    enumerateTracksFromGuestLocked();
    mutexUnlock(&g_ttMutex);
}

int timeTrialTrackCount() {
    mutexLock(&g_ttMutex);
    if (g_trackCount == 0 || !g_tracksEnumeratedLive) {
        enumerateTracksFromGuestLocked();
    }
    const int n = g_trackCount;
    mutexUnlock(&g_ttMutex);
    return n;
}

const TimeTrialTrackEntry* timeTrialTrackAt(int index) {
    if (index < 0 || index >= g_trackCount) return nullptr;
    return &g_tracks[index];
}

int timeTrialFindTrackIndex(int trackId) {
    for (int i = 0; i < g_trackCount; ++i) {
        if (g_tracks[i].trackId == trackId) return i;
    }
    return g_trackCount > 0 ? 0 : -1;
}

void customRaceRequestLaunch(int trackId, int raceMode, int laps, int numOpponents,
                             int startingGridPos, bool autoPickModCar,
                             bool draftingEnabled, int opponentPreset,
                             const char* opponentIdsCsv) {
    mutexLock(&g_ttMutex);
    if (opponentIdsCsv != nullptr && opponentIdsCsv[0] != '\0') {
        std::snprintf(g_pendingOppIds, sizeof(g_pendingOppIds), "%s", opponentIdsCsv);
    } else {
        std::snprintf(g_pendingOppIds, sizeof(g_pendingOppIds), "609,155,156,6,2");
    }
    mutexUnlock(&g_ttMutex);
    g_pendingTrackId.store(trackId, std::memory_order_release);
    g_pendingRaceMode.store(raceMode, std::memory_order_release);
    g_pendingLaps.store(laps, std::memory_order_release);
    g_pendingOpponents.store(numOpponents, std::memory_order_release);
    g_pendingGridPos.store(startingGridPos, std::memory_order_release);
    g_pendingAutoModCar.store(autoPickModCar, std::memory_order_release);
    g_pendingDrafting.store(draftingEnabled, std::memory_order_release);
    g_pendingOppPreset.store(opponentPreset, std::memory_order_release);
    g_pendingLockedCarDesc.store(0, std::memory_order_release);
    g_pendingForceStockTrack.store(false, std::memory_order_release);
    g_pendingRawGameMode.store(-1, std::memory_order_release);
    g_pendingLaunch.store(true, std::memory_order_release);
}

void timeTrialRequestLaunch(int trackId, bool continuousHotlap, bool autoPickModCar) {
    customRaceRequestLaunch(trackId, continuousHotlap ? 0 : 1, continuousHotlap ? 99 : 1,
                            0, 1, autoPickModCar, false, 0, nullptr);
}

void timeTrialRequestRestart() {
    const platform::SwitchSettings& s = switchPlatformSettings();
    mutexLock(&g_ttMutex);
    const bool customActive = g_live.sessionActive && g_lastLaunch.valid;
    const LastRaceLaunchSnapshot snap = g_lastLaunch;
    mutexUnlock(&g_ttMutex);

    if (customActive) {
        // Custom Race / Time Trial Instant Restart: lock the EXACT active car, track & mode!
        customRaceRequestLaunch(snap.trackId, snap.raceMode, snap.laps, snap.numOpponents,
                                snap.startingGridPos, false, snap.draftingEnabled,
                                snap.opponentPreset, snap.opponentIds);
        g_pendingLockedCarDesc.store(snap.carDescPtr, std::memory_order_release);
        g_pendingForceStockTrack.store(!snap.useTrackModOverlay, std::memory_order_release);
        g_pendingRawGameMode.store(-1, std::memory_order_release);
        return;
    }

    // Stock Career Race Instant Restart: read the LIVE active Career track, car, mode, laps & opponents
    // directly from guest memory so Instant Restart NEVER swaps to Tab 4's unrelated car or track!
    int liveTrackId = s.timeTrialTrackId;
    int liveRaceMode = s.customRaceMode;
    int liveLaps = s.customRaceLaps;
    int liveOpps = s.customRaceOpponents;
    int liveRawGm = -1;
    uintptr_t liveCarDesc = 0;
    bool liveForceStock = false;

    if (loaderMainImageMapped()) {
        const uintptr_t bias = resolveMainImageLoadBias();
        const uintptr_t G = raceStateResolveGlobal();
        const uintptr_t tm = resolveTrackManager(bias);
        if (bias != 0 && G != 0 && isReadableRange(G, 0x13000)) {
            if (isReadableRange(G + kGlobalSelectedCarDescOff, sizeof(uintptr_t))) {
                const uintptr_t cd = *reinterpret_cast<const uintptr_t*>(G + kGlobalSelectedCarDescOff);
                if (cd != 0 && isReadableRange(cd, 16)) {
                    liveCarDesc = cd;
                }
            }
            if (tm != 0 && isReadableRange(tm, sizeof(uintptr_t))) {
                const uintptr_t curTd = *reinterpret_cast<const uintptr_t*>(tm);
                if (curTd != 0 && isReadableRange(curTd + 0x30, 16)) {
                    using GetProtIntFn = int32_t (*)(uintptr_t);
                    auto getProtInt = reinterpret_cast<GetProtIntFn>(bias + kProtectedIntGetVa);
                    GuestTlsScope tls;
                    const int32_t tid = getProtInt(curTd + 0x30);
                    if (tid >= 0 && tid < 1024) {
                        liveTrackId = tid;
                        liveForceStock = !modManagerTrackOverlayArmed();
                    }
                }
            }
            const int32_t gm = *reinterpret_cast<const int32_t*>(G + kGlobalGameModeOff);
            const int32_t gl = *reinterpret_cast<const int32_t*>(G + kGlobalGameModeOff + 8);
            const int32_t go = *reinterpret_cast<const int32_t*>(G + kGlobalNumOpponentsOff);
            if (gm >= 0 && gm <= 32) {
                liveRawGm = gm;
                if (gm == kGameModeCup) liveRaceMode = 2;
                else if (gm == kGameModeElimination) liveRaceMode = 3;
                else if (gm == kGameModeHeadToHead) liveRaceMode = 4;
                else if (gm == kGameModeEndurance) liveRaceMode = 5;
                else if (gm == kGameModeSpeedRecord) liveRaceMode = 6;
                else if (gm == kGameModeAutocross) liveRaceMode = 7;
                else if (gm == kGameModeSpeedSnap) liveRaceMode = 8;
                else if (gm == kGameModeHunter) liveRaceMode = 9;
                else if (gm == kGameModeTimeTrial) liveRaceMode = 1;
                else liveRaceMode = 10;
            }
            if (gl >= 1 && gl <= 99) liveLaps = gl;
            if (go >= 0 && go <= 21) liveOpps = go;
        }
    }

    customRaceRequestLaunch(liveTrackId, liveRaceMode, liveLaps, liveOpps, 0,
                            false, false, 0, nullptr);
    g_pendingLockedCarDesc.store(liveCarDesc, std::memory_order_release);
    g_pendingForceStockTrack.store(liveForceStock, std::memory_order_release);
    g_pendingRawGameMode.store(liveRawGm, std::memory_order_release);
}

void timeTrialRequestReturnToMenu() {
    g_pendingReturnMenu.store(true, std::memory_order_release);
}

void timeTrialClearBestForCurrent(int trackId) {
    char recKey[128]{};
    buildRecordKey(trackId, recKey, sizeof(recKey));
    removeRecordByKey(recKey);
    mutexLock(&g_ttMutex);
    if (std::strcmp(g_activeRecord.key, recKey) == 0) {
        g_activeRecord = TimeTrialRecord{};
    }
    if (g_live.trackId == trackId) {
        g_live.bestLapSec = 0.0;
        g_live.bestS1Sec = 0.0;
        g_live.bestS2Sec = 0.0;
        g_live.bestS3Sec = 0.0;
        g_live.hasDelta = false;
    }
    mutexUnlock(&g_ttMutex);
}

const TimeTrialLiveState& timeTrialLiveState() {
    return g_live;
}

int timeTrialActiveRaceCamView() {
    return g_activeRaceCamView.load(std::memory_order_relaxed);
}

uint64_t timeTrialRaceCamBuildCount() {
    return g_raceCamBuildCalls.load(std::memory_order_relaxed);
}

bool timeTrialLookupRecord(int trackId, TimeTrialRecord* outRec) {
    if (outRec == nullptr) return false;
    char recKey[128]{};
    buildRecordKey(trackId, recKey, sizeof(recKey));
    findRecordByKey(recKey, outRec);
    return outRec->valid;
}

void pumpTimeTrialMode(unsigned long long frame) {
    checkAutoLaunchConfig();
    if (g_autoLaunchArmed && frame >= g_autoLaunchFrame && loaderMainImageMapped()) {
        const uintptr_t G = raceStateResolveGlobal();
        if (G != 0 && isReadableRange(G + kGlobalSceneStateOff, 4)) {
            const int32_t sc = *reinterpret_cast<const int32_t*>(G + kGlobalSceneStateOff);
            if (sc == 3) {  // MainMenu ready
                g_autoLaunchArmed = false;
                const platform::SwitchSettings& s = switchPlatformSettings();
                customRaceRequestLaunch(g_autoLaunchTrackId, g_autoLaunchRaceMode,
                                        g_autoLaunchLaps, g_autoLaunchOpponents,
                                        g_autoLaunchGridPos, s.timeTrialAutoModCar,
                                        g_autoLaunchDrafting, g_autoLaunchOppPreset,
                                        g_autoLaunchOppIds);
            }
        }
    }

    if (g_autoRestartFrame > 0 && frame >= g_autoRestartFrame && loaderMainImageMapped()) {
        g_autoRestartFrame = 0;
        timeTrialRequestRestart();
    }

    if (g_pendingReturnMenu.exchange(false, std::memory_order_acq_rel)) {
        g_relaunchAfterMenu = false;
        g_pendingLaunch.store(false, std::memory_order_release);
        executeReturnToMenu(frame);
        return;
    }

    if (g_relaunchAfterMenu) {
        if (loaderMainImageMapped()) {
            const uintptr_t G = raceStateResolveGlobal();
            if (G != 0 && isReadableRange(G + kGlobalSceneStateOff, 4)) {
                const int32_t sc = *reinterpret_cast<const int32_t*>(G + kGlobalSceneStateOff);
                const bool loadingCleared =
                    !isReadableRange(G + kGlobalLoadingScreenOff, sizeof(uintptr_t)) ||
                    (*reinterpret_cast<const uintptr_t*>(G + kGlobalLoadingScreenOff) == 0);
                if (sc == 3 && loadingCleared) {
                    if (g_relaunchMenuReadyFrame == 0) {
                        g_relaunchMenuReadyFrame = frame;
                    } else if (frame >= g_relaunchMenuReadyFrame + 30ULL) {
                        g_relaunchAfterMenu = false;
                        g_relaunchMenuReadyFrame = 0;
                        const int tid = g_pendingTrackId.load(std::memory_order_acquire);
                        const int rMode = g_pendingRaceMode.load(std::memory_order_acquire);
                        const int laps = g_pendingLaps.load(std::memory_order_acquire);
                        const int opps = g_pendingOpponents.load(std::memory_order_acquire);
                        const int grid = g_pendingGridPos.load(std::memory_order_acquire);
                        const bool autoCar = g_pendingAutoModCar.load(std::memory_order_acquire);
                        const bool draft = g_pendingDrafting.load(std::memory_order_acquire);
                        const int oppPreset = g_pendingOppPreset.load(std::memory_order_acquire);
                        char oppIds[128]{};
                        mutexLock(&g_ttMutex);
                        std::snprintf(oppIds, sizeof(oppIds), "%s", g_pendingOppIds);
                        mutexUnlock(&g_ttMutex);
                        executeDirectCustomRaceLaunch(tid, rMode, laps, opps, grid, autoCar,
                                                      draft, oppPreset, oppIds, frame);
                        return;
                    }
                }
            }
        }
    } else if (g_pendingLaunch.load(std::memory_order_acquire)) {
        int32_t curScene = 0;
        if (loaderMainImageMapped()) {
            const uintptr_t G = raceStateResolveGlobal();
            if (G != 0 && isReadableRange(G + kGlobalSceneStateOff, 4)) {
                curScene = *reinterpret_cast<const int32_t*>(G + kGlobalSceneStateOff);
            }
        }
        if (curScene == 2) {
            // Mid-loading transition: wait cleanly until scene finishes loading.
            syncActiveAcCarPhysics(frame);
            updateTimeTrialTelemetry(frame);
            return;
        }
        if (curScene == 1) {
            // Already inside a live race (e.g. Restart or switching Custom Race):
            // return cleanly to MainMenu (scene 3) first so RR3 tears down the
            // active GameScene & RacerManager before we mutate them!
            g_pendingLaunch.store(false, std::memory_order_release);
            g_relaunchAfterMenu = true;
            g_relaunchMenuReadyFrame = 0;
            executeReturnToMenu(frame);
            return;
        }
        if (g_pendingLaunch.exchange(false, std::memory_order_acq_rel)) {
            const int tid = g_pendingTrackId.load(std::memory_order_acquire);
            const int rMode = g_pendingRaceMode.load(std::memory_order_acquire);
            const int laps = g_pendingLaps.load(std::memory_order_acquire);
            const int opps = g_pendingOpponents.load(std::memory_order_acquire);
            const int grid = g_pendingGridPos.load(std::memory_order_acquire);
            const bool autoCar = g_pendingAutoModCar.load(std::memory_order_acquire);
            const bool draft = g_pendingDrafting.load(std::memory_order_acquire);
            const int oppPreset = g_pendingOppPreset.load(std::memory_order_acquire);
            char oppIds[128]{};
            mutexLock(&g_ttMutex);
            std::snprintf(oppIds, sizeof(oppIds), "%s", g_pendingOppIds);
            mutexUnlock(&g_ttMutex);
            executeDirectCustomRaceLaunch(tid, rMode, laps, opps, grid, autoCar,
                                          draft, oppPreset, oppIds, frame);
            return;
        }
    }

    syncActiveAcCarPhysics(frame);
    updateTimeTrialTelemetry(frame);
}

void renderTimeTrialHud(int screenWidth, int screenHeight) {
    const platform::SwitchSettings& s = switchPlatformSettings();

    TimeTrialLiveState snap{};
    mutexLock(&g_ttMutex);
    snap = g_live;
    mutexUnlock(&g_ttMutex);

    const bool showFullHud = snap.sessionActive && snap.inRaceScene && s.timeTrialHudEnabled;
    const bool showManualPill = !showFullHud && snap.inRaceScene && s.manualTransmission && snap.hasLiveGearbox;
    if (!showFullHud && !showManualPill) {
        return;
    }
    const bool compactManualOnly = !showFullHud;

    guestViewSetHostBinding(true);

    // Save ALL GL state touched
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

    struct SavedAttr {
        GLint enabled, size, type, normalized, stride, buffer;
        void* ptr;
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
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    for (int i = 0; i < 2; ++i) {
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &savedAttr[i].enabled);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &savedAttr[i].size);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &savedAttr[i].type);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &savedAttr[i].normalized);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &savedAttr[i].stride);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &savedAttr[i].buffer);
        glGetVertexAttribPointerv(i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &savedAttr[i].ptr);
    }

    if (ensureHudGl()) {
        // Repaint HUD bitmap ONLY when displayed telemetry actually changes (zero
        // CPU/GPU work when paused or static!), throttled to ~12 Hz (83 ms) unless
        // gear/reverse/mode changed. Uses O(1) cached glyph bitmaps + ping-pong
        // double-buffered GL textures for < 0.3 ms repaint cost on real Switch!
        const uint64_t nowTick = armGetSystemTick();
        const uint64_t digest = computeHudVisualDigest(snap, compactManualOnly, s);
        const bool gearOrModeChanged =
            (g_hudLastGear != snap.liveGear) ||
            (g_hudLastReversing != snap.liveReversing) ||
            (g_hudLastManual != s.manualTransmission) ||
            (g_hudLastCompact != compactManualOnly);
        const bool digestChanged = (digest != g_hudLastDigest);
        const bool needRepaint =
            g_hudCanvas.empty() ||
            gearOrModeChanged ||
            (digestChanged &&
             armTicksToNs(nowTick - g_hudLastPaintTick) >= 83000000ULL);
        if (needRepaint) {
            const uint64_t tPaint0 = armGetSystemTick();
            g_hudTexIdx ^= 1;
            paintHudCanvas(snap, compactManualOnly);
            const uint64_t tPaint1 = armGetSystemTick();
            glBindTexture(GL_TEXTURE_2D, g_hudTex[g_hudTexIdx]);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kHudW, kHudH, GL_RGBA,
                            GL_UNSIGNED_BYTE, g_hudCanvas.data());
            const uint64_t tUpload1 = armGetSystemTick();
            g_hudLastPaintTick = nowTick;
            g_hudLastDigest = digest;
            g_hudLastGear = snap.liveGear;
            g_hudLastReversing = snap.liveReversing;
            g_hudLastManual = s.manualTransmission;
            g_hudLastCompact = compactManualOnly;
            static int s_hudPerfLogs = 0;
            if (s_hudPerfLogs < 8) {
                ++s_hudPerfLogs;
                const unsigned long long paintUs =
                    static_cast<unsigned long long>(armTicksToNs(tPaint1 - tPaint0) / 1000ULL);
                const unsigned long long uploadUs =
                    static_cast<unsigned long long>(armTicksToNs(tUpload1 - tPaint1) / 1000ULL);
                char diag[160];
                std::snprintf(diag, sizeof(diag),
                              "compact=%d paint_us=%llu upload_us=%llu glyphs=%u",
                              compactManualOnly ? 1 : 0, paintUs, uploadUs,
                              static_cast<unsigned>(g_hudGlyphUsed));
                appendGuestBootLine(kTimeTrialLogPath, "hud-perf",
                                    static_cast<unsigned long long>(s_hudPerfLogs),
                                    paintUs + uploadUs, diag);
            }
        } else {
            glBindTexture(GL_TEXTURE_2D, g_hudTex[g_hudTexIdx]);
        }

        const int sw = screenWidth > 0 ? screenWidth : 1280;
        const int sh = screenHeight > 0 ? screenHeight : 720;

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, sw, sh);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        glUseProgram(g_hudProg);
        if (g_hudLocTex >= 0) {
            glUniform1i(g_hudLocTex, 0);
        }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ARRAY_BUFFER, g_hudVbo);
        if (g_hudVboW != sw || g_hudVboH != sh) {
            const float scale = (sh >= 1000) ? 1.25f : 0.92f;
            const float drawW = kHudW * scale;
            const float drawH = kHudH * scale;
            const float leftPx = 0.5f * (sw - drawW);
            const float topPx = 12.0f * scale;

            const float x0 = (leftPx / sw) * 2.0f - 1.0f;
            const float x1 = ((leftPx + drawW) / sw) * 2.0f - 1.0f;
            const float y1 = 1.0f - (topPx / sh) * 2.0f;
            const float y0 = 1.0f - ((topPx + drawH) / sh) * 2.0f;

            const float verts[16] = {
                x0, y0, 0.0f, 1.0f,
                x1, y0, 1.0f, 1.0f,
                x0, y1, 0.0f, 0.0f,
                x1, y1, 1.0f, 0.0f,
            };
            glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
            g_hudVboW = sw;
            g_hudVboH = sh;
        }
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, reinterpret_cast<void*>(0));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, reinterpret_cast<void*>(8));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    // Restore ALL GL state cleanly
    for (int i = 0; i < 2; ++i) {
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(savedAttr[i].buffer));
        glVertexAttribPointer(i, savedAttr[i].size > 0 ? savedAttr[i].size : 4,
                              savedAttr[i].type ? static_cast<GLenum>(savedAttr[i].type) : GL_FLOAT,
                              static_cast<GLboolean>(savedAttr[i].normalized),
                              savedAttr[i].stride, savedAttr[i].ptr);
        if (savedAttr[i].enabled) glEnableVertexAttribArray(i);
        else glDisableVertexAttribArray(i);
    }
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrayBuf));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(prevElemBuf));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glActiveTexture(static_cast<GLenum>(prevActiveTex));
    glUseProgram(static_cast<GLuint>(prevProg));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, prevUnpack);
    glBlendFuncSeparate(static_cast<GLenum>(prevBlendSrcRgb),
                        static_cast<GLenum>(prevBlendDstRgb),
                        static_cast<GLenum>(prevBlendSrcA),
                        static_cast<GLenum>(prevBlendDstA));
    glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
    if (hadScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (hadDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (hadCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (hadBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);

    guestViewSetHostBinding(false);
}

}  // namespace rr3
