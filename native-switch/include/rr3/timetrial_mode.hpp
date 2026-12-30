#pragma once

#include <cstddef>
#include <cstdint>

namespace rr3 {

constexpr int kTimeTrialGhostBins = 128;
constexpr int kMaxTimeTrialTracks = 256;

struct TimeTrialTrackEntry {
    int trackId{-1};
    char name[96]{};
    char rawVenue[40]{};
    char rawVariant[32]{};
    bool isModOverride{false};
};

struct TimeTrialRecord {
    bool valid{false};
    char key[128]{};       // e.g. "track_22:stock" or "mod_acningbo_easttrack:mod_wuling"
    double bestLapSec{0.0};
    double bestS1Sec{0.0};
    double bestS2Sec{0.0};
    double bestS3Sec{0.0};
    float ghostBinSec[kTimeTrialGhostBins]{};
};

struct TimeTrialLiveState {
    bool sessionActive{false};   // True while inside a launched Time Trial or Custom Cup race
    bool inRaceScene{false};     // CGlobal + 448 == 1
    int trackId{22};
    bool continuousHotlap{true};
    bool isCustomCup{false};     // True when launched in an AI-opponent Custom Race Mode
    int raceMode{0};             // 0..10 (Hotlap, 1-Lap TT, Cup, Elim, H2H, Endur, SpdRec, AutoX, SpdSnap, Hunter, Sandbox)
    bool draftingEnabled{false}; // True when slipstreaming / drafting is active
    int totalLaps{99};
    int numOpponents{0};
    int startingGridPos{1};      // 1-based starting grid slot (1=Pole..22=P22)
    int liveRacePos{0};          // 1-based live race position (0 = unavailable)
    bool useKilometerUnits{true}; // Synced from RR3 PlayerProfile bKilometerUnits (G + 0x10CE1)
    char trackLabel[96]{};
    char carLabel[96]{};

    int lapNumber{0};
    bool lapValid{true};         // Cleared if off-track cut detected on current lap
    bool timerRunning{false};    // Starts once car moves past launch line

    double currentLapSec{0.0};
    double lastLapSec{0.0};
    double bestLapSec{0.0};
    double curS1Sec{0.0};
    double curS2Sec{0.0};
    double curS3Sec{0.0};
    double bestS1Sec{0.0};
    double bestS2Sec{0.0};
    double bestS3Sec{0.0};
    bool hasDelta{false};
    double deltaSec{0.0};        // Negative = ahead of PB (green), positive = behind (red)
    float lapProgress{0.0f};     // [0..1)
    float speedKph{0.0f};
    float speedMph{0.0f};
    float slipAngleDeg{0.0f};    // Real physical lateral slip angle from CarPhysicsBody
    bool hasLiveGearbox{false};  // True when live RR3 Gearbox (CAR+0x450) telemetry is active
    int liveGear{0};             // 0-based live RR3 gear (0=1st, 1=2nd, ..., -1=Neutral/Reverse)
    int liveNumGears{0};         // Active RR3 Gearbox::numGears (1=1-speed EV, 2=2-speed Taycan, etc.)
    float liveRpmFrac{0.0f};     // Live RR3 currentRpm / redlineRpm in [0..1]
    bool liveReversing{false};   // Car + 0x80C (2060) reverse gear flag
    float liveRpm{0.0f};         // Live RR3 Gearbox::currentRpm
    int liveShiftMode{0};        // Live RR3 Gearbox + 0x2A0 (0=Auto, 1=ManualRev, 2=Manual)
    int liveSurfaceType{0};      // 0=Tarmac, 1=Gravel, 2=Dirt, 3=Grass, 4=Concrete, 5=Snow
    uint32_t liveFmcMask{0};     // Raw aggregate CarPhysicsBody + 0xEB4 FMC bitmask
    float liveLooseWheelFrac{0.0f}; // [0..1] fraction of wheels on loose/kerb surface
    float lateralOffsetM{0.0f};
    int validLapsCompleted{0};
    char lastEventMsg[96]{};
    int lastEventFrames{0};
};

// Track catalog enumeration (reads live TrackManager safely + merges AC Track Mod tags)
int timeTrialTrackCount();
const TimeTrialTrackEntry* timeTrialTrackAt(int index);
int timeTrialFindTrackIndex(int trackId);
void timeTrialRefreshTrackCatalog();

// Launch / Restart / Exit commands (safe to invoke from L+R+- menu; executed on guest thread)
void timeTrialRequestLaunch(int trackId, bool continuousHotlap, bool autoPickModCar);
void customRaceRequestLaunch(int trackId, int raceMode, int laps, int numOpponents,
                             int startingGridPos, bool autoPickModCar,
                             bool draftingEnabled = false,
                             int opponentPreset = 0,
                             const char* opponentIdsCsv = nullptr);
void timeTrialRequestRestart();
void timeTrialRequestReturnToMenu();
void timeTrialClearBestForCurrent(int trackId);

// Live steering input bridge for NFS 2015 Dynamic Chase Camera (called from guest_input.cpp)
void timeTrialSetLiveSteerInput(float steerAxis, float throttleAxis, float brakeAxis);

// Active RaceCamera view enum observed by BuildMatrix hook:
//   0 = Chase (Behind), 1 = Cockpit, 3 = Bonnet, 4 = Bumper, -1 = not in race
int timeTrialActiveRaceCamView();
uint64_t timeTrialRaceCamBuildCount();

// v0.88.0 lock-free driving telemetry getters for @gfx-shader & HD Rumble:
//   surfaceType: 0=Tarmac, 1=Gravel, 2=Dirt, 3=Grass, 4=Concrete, 5=Snow
int timeTrialLiveSurfaceType();
float timeTrialLiveLooseFraction();
bool timeTrialLiveOnKerb();
float timeTrialLiveSteerAxis();

// Query live telemetry & PB for UI / HUD / logs
const TimeTrialLiveState& timeTrialLiveState();
bool timeTrialLookupRecord(int trackId, TimeTrialRecord* outRec);

// Called once per frame on the guest input thread (pumpGuestInput)
void pumpTimeTrialMode(unsigned long long frame);

// Called on the render thread right before renderGuestMoneyOverlay()
void renderTimeTrialHud(int screenWidth, int screenHeight);

// v0.40.0 / v0.42.0: Pre-seal hooks installed by multi_dso_linker.cpp right after RELRO
// relocation & before sealing Perm_Rx:
//   - RuleSet_StandardGrid / MLGrid starting grid position override
//   - RaceCamera::BuildMatrix NFS 2015 Dynamic Drift Chase Camera hook
void timeTrialGetCustomGridHooks(uintptr_t* outApplyHook, uintptr_t* outPlaceHook);
void timeTrialNotifyCustomGridPreSealed(uintptr_t origApplyAddr, uintptr_t origPlaceAddr, int patchedSlots);
void timeTrialGetChaseCamHook(uintptr_t* outBuildMatrixHook);
void timeTrialNotifyChaseCamPreSealed(uintptr_t origBuildMatrixAddr, int patchedSlots);

}  // namespace rr3
