// The Switch controller -> the guest's ControllerManager.
//
// TWO THINGS THIS FILE DECIDES, and both of them are about the TRIGGER.
//
// 1. WHAT A TRIGGER IS, AND WHAT IT IS WORTH.
//
//    THE GUEST'S CONVENTION. The guest's own Java
//    (reverse/java/sources/com/firemint/realracing/ControllerManager.java)
//    reads an Android trigger as a MotionEvent axis and hands it straight to
//    the guest: SetJoystickValues(id, l, AXIS_LTRIGGER) and
//    SetJoystickValues(id, r, AXIS_RTRIGGER) (ControllerManager.java:491-492),
//    which is SetJoystickValueJNI(id, value, ordinal) with the ordinals 4 and
//    5 of the ControllerAxis enum. Android normalises a one-sided trigger
//    axis to 0..1 with 1.0 = fully pressed, and the guest passes the value
//    through unchanged. So the port sends 0..1 too: 0.0 is released, 1.0 is
//    fully pressed, and anything between is a partial press.
//
//    WHAT libnx ACTUALLY EXPOSES. There is NO analogue trigger in the
//    ordinary Npad state: HidNpadCommonState (hid.h:1072) has no trigger
//    field at all, so on a Pro Controller ZL and ZR are plain digital
//    buttons. The only analogue trigger libnx can deliver is the GameCube
//    one: PadState.gc_triggers[] (runtime/pad.h:25), raw 0x0..0x7FFF
//    (hid.h:1094-1095), read with padGetGcTriggerPos().
//
//    WHY THE PORT HAD NONE. libnx's padUpdate() fills gc_triggers only on
//    the branch where the controller reports HidNpadStyleTag_NpadGc (libnx
//    pad.o, padUpdate: "tbnz w20, #5" on the style set returned by
//    hidGetNpadStyleSet). The Gc style has to be declared to the HID
//    service first, and padConfigureInput() is the only supported way to do
//    that: it ends in hidSetSupportedNpadStyleSet(style_set) (libnx pad.o,
//    padConfigureInput). The port declared HidNpadStyleSet_NpadStandard,
//    which does NOT contain NpadGc (hid.h:245: FullKey|Handheld|JoyDual|
//    JoyLeft|JoyRight), so the analogue trigger could never arrive and the
//    port sent ZL/ZR as 1.0/0.0 -- all or nothing.
//
//    So the trigger is now read as: the analogue value when the controller
//    actually has one, and the digital ZL/ZR bit otherwise. A Pro Controller
//    gets the digital reading (it has no analogue trigger), a GameCube
//    Controller gets the analogue one, and neither loses the button.
//
// 2. THE SCRIPTED PAD, which is how the experiments are driven.
//
//    The script lives on the card at sdmc:/switch/rr3-native-rehost/rr3-pad.txt
//    and its format is:
//
//        [at <frame>] lx=<f> ly=<f> rx=<f> ry=<f> lt=<f> rt=<f> b=<hex>
//
//    EVERY KEY IS OPTIONAL and a key that is absent keeps the value it had
//    before, so a script is a list of states over time rather than a list of
//    complete snapshots. `at <frame>` is the PORT'S frame counter (the same
//    counter the touch script uses), never a wall clock. The axis keys are
//    the guest's own ControllerAxis ordinals, in the guest's own units:
//    lx/ly = AXIS_LTHUMB_X/Y (0/1), rx/ry = AXIS_RTHUMB_X/Y (2/3),
//    lt/rt = AXIS_LTRIGGER/AXIS_RTRIGGER (4/5). The sticks are signed
//    (-1..1); the triggers are 0..1, 1.0 = fully pressed. `b` is a HEX
//    bitmask over the guest's ControllerButtons ORDINALS (bit 0 = BTN_A,
//    bit 2 = BTN_X, bit 6 = BTN_L2, bit 7 = BTN_R2, bit 8 = BTN_DPAD_LEFT),
//    which is the guest's own numbering, not the Switch's.
//
//    THE LAST LINE WHOSE "at" FRAME IS <= THE CURRENT FRAME APPLIES. A
//    script with no line at or before the current frame does not apply, and
//    the physical controller is used instead.
//
//    The format and the parser that implements it are pinned by
//    native-switch/tests/test_guest_pad_script_format.py, so the format
//    documented here is the format that parses.

#include "rr3/guest_input.hpp"

#include "rr3/elf_preflight.hpp"
#include "rr3/gamepad.hpp"
#include "rr3/gfx_backend.hpp"
#include "rr3/raw_hid.hpp"
#include "rr3/guest_action.hpp"
#include "rr3/guest_filesystem.hpp"
#include "rr3/guest_input_doors.hpp"
#include "rr3/guest_touch.hpp"
#include "rr3/guest_touch_hw.hpp"
#include "rr3/guest_view_trace.hpp"
#include "rr3/race_metrics_probe.hpp"
#include "rr3/race_state_probe.hpp"
#include "rr3/recovery_guard.hpp"
#include "rr3/switch_platform.hpp"
#include "rr3/timetrial_mode.hpp"
#include "rr3/ui_control_probe.hpp"
#include "rr3/front_end_driver.hpp"

#include <switch.h>

#include <cmath>
#include <cstdio>

namespace rr3 {
namespace {

// ControllerManager.ControllerButtons ordinals (Java enum order).
enum GuestButton : int {
    kBtnA = 0,
    kBtnB = 1,
    kBtnX = 2,
    kBtnY = 3,
    kBtnL1 = 4,
    kBtnR1 = 5,
    kBtnL2 = 6,
    kBtnR2 = 7,
    kBtnDpadLeft = 8,
    kBtnDpadRight = 9,
    kBtnDpadUp = 10,
    kBtnDpadDown = 11,
    kBtnSelect = 12,
    kBtnStart = 13,
    kBtnDpadCenter = 14,
};

enum GuestAxis : int {
    kAxisLThumbX = 0,
    kAxisLThumbY = 1,
    kAxisRThumbX = 2,
    kAxisRThumbY = 3,
    kAxisLTrigger = 4,
    kAxisRTrigger = 5,
};

// The Npad style set the port declares to the HID service.
//
// The GameCube-controller style is the ONLY style that carries an analogue
// trigger, so it has to be declared for the analogue value to arrive at all
// (libnx's padConfigureInput ends in hidSetSupportedNpadStyleSet, and
// padUpdate reads gc_triggers only where the controller reports NpadGc).
// The standard styles are kept because they are what the port's sticks and
// buttons come from.
constexpr u32 kNpadStyleSet =
    HidNpadStyleSet_NpadStandard | HidNpadStyleTag_NpadGc;

// The raw analogue trigger is 0x0..0x7FFF (hid.h:1094-1095).
constexpr float kGcTriggerFull = 32767.0f;

// In-race HUD shortcut taps triggered by physical controller buttons:
//   Y / Minus (-) -> top-right Camera button (1240, 26 in 1280x720 view coords)
//   Plus (+)      -> top-left Pause button   (  25, 25 in 1280x720 view coords)
// Coordinates were measured directly from the 1280x720 live race HUD and scale
// proportionally with gfxViewWidth() / gfxViewHeight().
struct HudShortcutTap {
    bool active{false};
    int x{0};
    int y{0};
    unsigned int endFrame{0};
    unsigned int cooldownUntil{0};
};
HudShortcutTap g_hudShortcut{};
uint32_t g_prevCanonicalButtons = 0;
uint64_t g_prevHeldNpad = 0;

bool isSwitchBindHeld(uint64_t held, platform::SwitchBindButton btn) {
    using platform::SwitchBindButton;
    switch (btn) {
        case SwitchBindButton::ZR: return (held & HidNpadButton_ZR) != 0;
        case SwitchBindButton::ZL: return (held & HidNpadButton_ZL) != 0;
        case SwitchBindButton::R: return (held & HidNpadButton_R) != 0;
        case SwitchBindButton::L: return (held & HidNpadButton_L) != 0;
        case SwitchBindButton::SR: return (held & HidNpadButton_AnySR) != 0;
        case SwitchBindButton::SL: return (held & HidNpadButton_AnySL) != 0;
        case SwitchBindButton::A: return (held & HidNpadButton_A) != 0;
        case SwitchBindButton::B: return (held & HidNpadButton_B) != 0;
        case SwitchBindButton::X: return (held & HidNpadButton_X) != 0;
        case SwitchBindButton::Y: return (held & HidNpadButton_Y) != 0;
        case SwitchBindButton::DpadUp: return (held & HidNpadButton_Up) != 0;
        case SwitchBindButton::DpadDown: return (held & HidNpadButton_Down) != 0;
        case SwitchBindButton::DpadLeft: return (held & HidNpadButton_Left) != 0;
        case SwitchBindButton::DpadRight: return (held & HidNpadButton_Right) != 0;
        case SwitchBindButton::L3: return (held & HidNpadButton_StickL) != 0;
        case SwitchBindButton::R3: return (held & HidNpadButton_StickR) != 0;
        case SwitchBindButton::Plus: return (held & HidNpadButton_Plus) != 0;
        case SwitchBindButton::Minus: return (held & HidNpadButton_Minus) != 0;
        case SwitchBindButton::None:
        default: return false;
    }
}

void serviceHudShortcutTap(void* jniEnvironment, void* activityObject,
                           unsigned int frame) {
    if (!g_hudShortcut.active || frame < g_hudShortcut.endFrame) {
        return;
    }
    g_hudShortcut.active = false;
    injectGuestTouchEvent(jniEnvironment, activityObject,
                          GuestTouchAction::End, 0,
                          g_hudShortcut.x, g_hudShortcut.y,
                          true, "hud-shortcut-up");
}

void triggerHudShortcutTap(void* jniEnvironment, void* activityObject,
                           unsigned int frame, int refX1280, int refY720,
                           const char* phase) {
    if (g_hudShortcut.active || frame < g_hudShortcut.cooldownUntil ||
        !guestTouchInputReady()) {
        return;
    }
    const int viewW = gfxViewWidth() > 0 ? gfxViewWidth() : 1280;
    const int viewH = gfxViewHeight() > 0 ? gfxViewHeight() : 720;
    const int x = (refX1280 * viewW) / 1280;
    const int y = (refY720 * viewH) / 720;
    const GuestTouchState before = readGuestTouchState();
    if (before.valid && before.down) {
        injectGuestTouchEvent(jniEnvironment, activityObject,
                              GuestTouchAction::Release, before.pointerId,
                              before.x, before.y, false,
                              "hud-shortcut-release");
    }
    injectGuestTouchEvent(jniEnvironment, activityObject,
                          GuestTouchAction::Begin, 0, x, y,
                          false, phase);
    g_hudShortcut.active = true;
    g_hudShortcut.x = x;
    g_hudShortcut.y = y;
    g_hudShortcut.endFrame = frame + 2u;
    g_hudShortcut.cooldownUntil = frame + 14u;
}

// Java: void SetButtonValueJNI(int id, boolean pressed, int ordinal)
using SetButtonFn = void (*)(void* env, void* self, int id, int pressed,
                             int ordinal);
// Java: void SetJoystickValueJNI(int id, float value, int axisOrdinal)
using SetJoystickFn = void (*)(void* env, void* self, int id, float value,
                               int axis);
// Java: void ControllerConnectedJNI(String name, String desc, int id, int flags)
using ControllerConnectedFn = void (*)(void* env, void* self, void* name,
                                       void* desc, int id, int flags);

SetButtonFn g_setButton = nullptr;
SetJoystickFn g_setJoystick = nullptr;
ControllerConnectedFn g_connected = nullptr;
bool g_ready = false;
bool g_connectedIssued = false;
const char* g_progressPath = nullptr;
float g_lastLx = 0, g_lastLy = 0, g_lastRx = 0, g_lastRy = 0;
float g_lastLt = 0, g_lastRt = 0;

// What the port last handed to the guest, in the guest's own numbering.
//
// This is the instrument's left-hand side: it says what the guest was TOLD,
// so the read-back of the guest's own storage can be compared against it. Only
// values that were actually pushed are recorded, so "pushed" and "the guest
// holds" mean the same thing when they agree.
GuestPushedInput g_pushed = {};
// The port's own frame counter. The frame loop pumps input once per
// iteration, just before the guest's render call, so this tracks the guest's
// frame number to within one.
unsigned long long g_frameCounter = 0;
// The last button state pushed per guest ordinal.
//
// BOTH the scripted pad and the physical path speak the guest's own
// numbering, so there is ONE array of last-states for all fifteen
// ordinals: the physical path used to keep its own per-button state in
// libnx masks, and that is gone now that the mapping layer produces guest
// ordinals.
bool g_lastOrdinal[15] = {};

// THE GAMEPAD MAPPING.
//
// The card may carry a mapping file at
//   sdmc:/switch/rr3-native-rehost/rr3-gamepad.txt
// that says which canonical input drives which guest control, and WHO owns
// the car: the port's own closed loop, the human, or the human with the
// loop filling in the gaps.
//
// WITHOUT THE FILE THE BUILT-IN DEFAULTS APPLY, and those defaults are the
// port's MEASURED behaviour, exactly: ZR drove BTN_A and BTN_R2 and the
// right trigger axis, ZL drove BTN_L2 and the left trigger axis, the left
// stick click drove BTN_START, the right stick click drove BTN_DPAD_CENTER,
// and the sticks went across as (x, -y).  So a user with no file gets the
// behaviour that was measured to work, and a user with a file gets to say
// otherwise.
//
// A FILE WITH A BAD LINE LEAVES THE DEFAULTS IN PLACE.  The port must not
// drive the car with half a mapping: a throttle that lost its binding is
// worse than the throttle the user had.
//
// THE BUFFER IS 32 KiB, NOT 8 KiB.  An 8 KiB buffer silently truncated the
// shipped 9,021-byte mapping file to 8,191 bytes -- and because the tail
// happened to be comments the file still parsed, so the truncation was
// invisible.  A truncated mapping file is a file that does not say what it
// says, and the only defence is a buffer that cannot truncate it.
constexpr const char* kGamepadMappingPath =
    "sdmc:/switch/rr3-native-rehost/rr3-gamepad.txt";
constexpr size_t kGamepadMappingTextSize = 32768;

rr3::gamepad::Mapping g_gamepadMapping;
bool g_gamepadMappingLoaded = false;
char g_gamepadMappingText[kGamepadMappingTextSize] = {};

// Reads the mapping file and reports what it found.
//
// The report is an INSTRUMENT: "the file was not read" and "the file was
// read and it says nothing" have to be different observations, or a dead
// controller and a mis-mapped one look the same.
void loadGamepadMapping() {
    rr3::gamepad::mappingSetDefaults(&g_gamepadMapping);
    g_gamepadMappingLoaded = false;

    std::FILE* file = std::fopen(kGamepadMappingPath, "rb");
    if (file == nullptr) {
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                       "file=absent path=%s fallback=defaults mode=%d "
                       "deadzone=%.3f bindings=%d",
                       kGamepadMappingPath, g_gamepadMapping.autopilot,
                       static_cast<double>(g_gamepadMapping.deadzone),
                       g_gamepadMapping.bindingCount);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gamepad-map", 0, 0, detail);
        return;
    }
    const size_t read =
        std::fread(g_gamepadMappingText, 1, kGamepadMappingTextSize - 1, file);
    std::fclose(file);
    g_gamepadMappingText[read] = '\0';

    rr3::gamepad::Mapping parsed;
    int errorLine = 0;
    const bool ok =
        rr3::gamepad::parseMappingText(g_gamepadMappingText, &parsed, &errorLine);
    if (!ok) {
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                       "file=present path=%s parsed=0 error_line=%d "
                       "fallback=defaults bytes=%zu",
                       kGamepadMappingPath, errorLine, read);
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "gamepad-map", 0, 0, detail);
        return;
    }
    g_gamepadMapping = parsed;
    g_gamepadMappingLoaded = true;
    int explicitCount = 0;
    for (int i = 0; i < g_gamepadMapping.bindingCount; ++i) {
        if (!g_gamepadMapping.bindings[i].fromDefault) {
            ++explicitCount;
        }
    }
    char detail[224];
    std::snprintf(detail, sizeof(detail),
                   "file=present path=%s parsed=1 error_line=0 mode=%d "
                   "deadzone=%.3f bindings=%d from_file=%d bytes=%zu%s",
                   kGamepadMappingPath, g_gamepadMapping.autopilot,
                   static_cast<double>(g_gamepadMapping.deadzone),
                   g_gamepadMapping.bindingCount, explicitCount, read,
                   (read >= kGamepadMappingTextSize - 1) ? " TRUNCATED" : "");
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "gamepad-map", 0, 0, detail);
}

// The state of the controller this frame, and the state that went to the
// guest.  Logged every 300 frames so the log can answer "did the port see
// my controller?" and "what did the guest get?".
void logGamepadState(unsigned long long frame, const rr3::gamepad::State& canonical,
                     const rr3::gamepad::GuestState& guest, bool driving,
                     int mode) {
    if (!rr3::gfxPerCallLog()) {
        return;
    }
    static unsigned long long s_lastLogged = 0;
    if (frame < s_lastLogged + 300ULL) {
        return;
    }
    s_lastLogged = frame;
    char detail[288];
    std::snprintf(
        detail, sizeof(detail),
        "f=%llu mode=%d driving=%d mapped=%d buttons=0x%08x lx=%.3f ly=%.3f "
        "rx=%.3f ry=%.3f lt=%.3f rt=%.3f guest_buttons=0x%04x "
        "guest_lx=%.3f guest_lt=%.3f guest_rt=%.3f",
        frame, mode, driving ? 1 : 0, g_gamepadMappingLoaded ? 1 : 0,
        canonical.buttons, static_cast<double>(canonical.sticks[0]),
        static_cast<double>(canonical.sticks[1]),
        static_cast<double>(canonical.sticks[2]),
        static_cast<double>(canonical.sticks[3]),
        static_cast<double>(canonical.triggers[0]),
        static_cast<double>(canonical.triggers[1]), guest.buttons,
        static_cast<double>(guest.axes[0]), static_cast<double>(guest.axes[4]),
        static_cast<double>(guest.axes[5]));
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "gamepad-state", 0, 0, detail);
}

// THE SCRIPTED PATH'S OWN INSTRUMENT.
//
// WHY IT IS HERE: the gamepad-state line is on the PHYSICAL path, so a round
// whose script drove the guest had NO instrument at all -- which is exactly
// the round where the question "did the human's input reach the car?" was
// being asked and could not be answered.
//
// MEASURED 2026-11-04: the port's own loop folded its steering into the
// script's axis, so the number the script asked for and the number the guest
// got were two different values, and NOTHING in the log said so.  Every round
// up to that point was therefore a measurement of the autopilot's driving
// with no instrument saying so.
//
// `lx_script` is what the script asked for, `lx_guest` is what went to the
// guest, and `loop_steered` says whether the closed loop overrode it.
void logScriptedState(unsigned long long frame, double lxScript, double lxGuest,
                      unsigned buttons, bool loopSteered, bool physicalActive,
                      int mode) {
    static unsigned long long s_lastLogged = 0;
    if (frame < s_lastLogged + 300ULL) {
        return;
    }
    s_lastLogged = frame;
    char detail[288];
    std::snprintf(detail, sizeof(detail),
                  "f=%llu mode=%d path=script lx_script=%.3f lx_guest=%.3f "
                  "buttons=0x%04x loop_steered=%d physical_active=%d",
                  frame, mode, lxScript, lxGuest, buttons,
                  loopSteered ? 1 : 0, physicalActive ? 1 : 0);
    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "scripted-state", 0, 0, detail);
}

void** jniTable(void* env) {
    return static_cast<void**>(*static_cast<void**>(env));
}

// One button, named by the guest's ControllerButtons ordinal.
//
// BOTH PATHS SPEAK THE GUEST'S OWN NUMBERING: the scripted pad because that
// is the guest's numbering and the bit index in the script's mask, and the
// physical path because the mapping layer outputs guest ordinals.  They
// meet here, and they share one "last state" array, so switching between
// them pushes exactly the difference and the guest never sees a stale
// button.
void emitOrdinalButton(void* env, void* self, int id, int ordinal, bool pressed,
                       bool* last) {
    if (pressed == *last) {
        return;
    }
    *last = pressed;
    if (g_setButton != nullptr) {
        g_setButton(env, self, id, pressed ? 1 : 0, ordinal);
        if (pressed) {
            g_pushed.buttons |= 1u << ordinal;
        } else {
            g_pushed.buttons &= ~(1u << ordinal);
        }
        ++g_pushed.pushes;
    }
}

void emitAxis(void* env, void* self, int id, float value, int axis,
              float* last) {
    // Send neutral on release or disconnect even when the last value was small.
    if (!rr3::gamepad::axisUpdateNeeded(value, *last)) {
        return;
    }
    *last = value;
    if (g_setJoystick != nullptr) {
        g_setJoystick(env, self, id, value, axis);
        g_pushed.axes[axis] = value;
        ++g_pushed.pushes;
    }
}

// The trigger value, in the guest's units (0..1, 1.0 = fully pressed).
//
// `index` is 0 for the left trigger and 1 for the right, which is the
// order of PadState.gc_triggers[].
//
// The analogue value is used when the controller reports one. It is not
// simply "greater than zero": a GameCube Controller reports an analogue
// trigger only while it is pressed, so zero means released, and the
// digital ZL/ZR bit is then the same thing. The digital bit is also what a
// Pro Controller has and all it has, so it stays the fallback -- dropping
// it would take the trigger away from every ordinary controller.
float triggerValue(const PadState* pad, uint64_t held, uint64_t digitalMask,
                   unsigned index) {
    const u32 raw = padGetGcTriggerPos(pad, index);
    if (raw > 0) {
        float value = static_cast<float>(raw) / kGcTriggerFull;
        return value > 1.0f ? 1.0f : value;
    }
    return (held & digitalMask) != 0 ? 1.0f : 0.0f;
}

// The one instrument that says what the HID service actually reports.
//
// It answers a question the source cannot: whether the controller at
// HidNpadIdType_No1 reports the GameCube style (which is what makes
// padUpdate fill gc_triggers at all), and what the analogue trigger
// reads. Without it, "the analogue trigger is zero" and "the analogue
// trigger is not being delivered" are the same observation.
void logTriggerState(unsigned long long frame, const PadState* pad,
                     uint64_t held) {
    if (!rr3::gfxPerCallLog()) {
        return;
    }
    static unsigned long long s_lastLogged = 0;
    if (frame < s_lastLogged + 300ULL) {
        return;
    }
    s_lastLogged = frame;
    const u32 controllerStyle = hidGetNpadStyleSet(HidNpadIdType_No1);
    char detail[224];
    std::snprintf(
        detail, sizeof(detail),
        "f=%llu controller_style=0x%08x gc_bit=%u supported_style=0x%08x "
        "gc_l=0x%05x gc_r=0x%05x buttons=0x%016llx",
        frame, controllerStyle,
        (controllerStyle & HidNpadStyleTag_NpadGc) != 0 ? 1u : 0u,
        padGetStyleSet(pad), padGetGcTriggerPos(pad, 0),
        padGetGcTriggerPos(pad, 1),
        static_cast<unsigned long long>(held));
    appendGuestBootLine(
        "sdmc:/switch/rr3-native-rehost.guest-view.log", "pad-trigger", 947, 0,
        detail);
}

// Npad heartbeat diagnostic.
// Reports connection type, seen press, buttons (hex), stick values, and autopilot injection.
// Emitted every 300 frames (5s) and on significant slot/button/analog/autopilot state change.
// Hard line budget of 128 lines with budget exhausted message.
void logNpadHeartbeat(unsigned long long frame, const rr3::gamepad::NpadSlotSnapshot& slot) {
    static unsigned s_heartbeatBudget = 0;
    constexpr unsigned kMaxHeartbeatBudget = 128;
    if (s_heartbeatBudget >= kMaxHeartbeatBudget) {
        return;
    }

    static rr3::gamepad::NpadSlotSnapshot s_lastLoggedSlot{};
    static unsigned long long s_lastLoggedFrame = 0;
    static bool s_firstLogged = false;

    const bool periodic = !s_firstLogged || (frame >= s_lastLoggedFrame + 300ULL);

    // Check significant change (gated to at least 15 frames between change-driven lines)
    bool changed = false;
    if (s_firstLogged && (frame >= s_lastLoggedFrame + 15ULL)) {
        if (slot.connected != s_lastLoggedSlot.connected ||
            slot.styleSet != s_lastLoggedSlot.styleSet ||
            slot.buttons != s_lastLoggedSlot.buttons ||
            slot.autopilotInjected != s_lastLoggedSlot.autopilotInjected) {
            changed = true;
        } else {
            auto delta = [](float a, float b) { const float d = a - b; return d < 0 ? -d : d; };
            if (delta(slot.lx, s_lastLoggedSlot.lx) >= 0.05f ||
                delta(slot.ly, s_lastLoggedSlot.ly) >= 0.05f ||
                delta(slot.rx, s_lastLoggedSlot.rx) >= 0.05f ||
                delta(slot.ry, s_lastLoggedSlot.ry) >= 0.05f ||
                delta(slot.lt, s_lastLoggedSlot.lt) >= 0.05f ||
                delta(slot.rt, s_lastLoggedSlot.rt) >= 0.05f) {
                changed = true;
            }
        }
    }

    if (!periodic && !changed) {
        return;
    }

    s_firstLogged = true;
    s_lastLoggedFrame = frame;
    s_lastLoggedSlot = slot;
    ++s_heartbeatBudget;

    const char* stateWord = rr3::gamepad::npadSlotStateWord(slot);
    const char* typeName = rr3::gamepad::npadStyleName(slot.styleSet);

    char detail[320];
    std::snprintf(detail, sizeof(detail),
                  "f=%llu state=%s type=%s seen_press=%d buttons=0x%016llx "
                  "lx=%.2f ly=%.2f rx=%.2f ry=%.2f lt=%.2f rt=%.2f "
                  "autopilot_injected=%d trigger=%s",
                  frame, stateWord, typeName, slot.everPressed ? 1 : 0,
                  static_cast<unsigned long long>(slot.buttons),
                  static_cast<double>(slot.lx), static_cast<double>(slot.ly),
                  static_cast<double>(slot.rx), static_cast<double>(slot.ry),
                  static_cast<double>(slot.lt), static_cast<double>(slot.rt),
                  slot.autopilotInjected ? 1 : 0,
                  periodic ? "periodic" : "change");

    appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                        "npad-heartbeat", static_cast<unsigned>(s_heartbeatBudget),
                        static_cast<unsigned long long>(slot.buttons), detail);

    if (s_heartbeatBudget == kMaxHeartbeatBudget) {
        appendGuestBootLine("sdmc:/switch/rr3-native-rehost.guest-view.log",
                            "npad-heartbeat", 0, 0, "budget exhausted (128 lines)");
    }
}

} // namespace

bool prepareGuestControllerInput() {
    // Declare the Npad style set the HID service should support.
    //
    // The port declares HidNpadStyleSet_NpadStandard at start-up, which does
    // NOT contain HidNpadStyleTag_NpadGc, and the GameCube style is the only
    // one that carries an analogue trigger. libnx's padConfigureInput() is
    // the only supported way to declare a style set (it ends in
    // hidSetSupportedNpadStyleSet), so it is called again here with the Gc
    // bit added.
    //
    // This runs BEFORE the first padUpdate (the frame loop pumps the pad
    // long after the guest is up) and it re-declares the same Npad id types,
    // so the only thing that changes is the added style bit.
    //
    // It is also the only way the analogue trigger can be CHECKED: the
    // pad-trigger line in the guest-view log records what the controller
    // actually reports, so "the analogue trigger is zero" and "the analogue
    // trigger is not being delivered" stop being the same observation.
    padConfigureInput(1, kNpadStyleSet);
    // THE MAPPING FILE, read once, before the first padUpdate.
    //
    // It decides both what the controller does to the guest and whether the
    // port's own closed loop is allowed to drive the car, so it has to be
    // in hand before the first frame that pushes anything.
    loadGamepadMapping();
    g_setButton = reinterpret_cast<SetButtonFn>(resolveMainImageExport(
        "Java_com_firemint_realracing_ControllerManager_SetButtonValueJNI"));
    g_setJoystick = reinterpret_cast<SetJoystickFn>(resolveMainImageExport(
        "Java_com_firemint_realracing_ControllerManager_SetJoystickValueJNI"));
    g_connected = reinterpret_cast<ControllerConnectedFn>(resolveMainImageExport(
        "Java_com_firemint_realracing_ControllerManager_ControllerConnectedJNI"));
    g_ready = g_setButton != nullptr && g_setJoystick != nullptr &&
              g_connected != nullptr;
    g_connectedIssued = false;
    // The touch path is a DIFFERENT set of guest exports
    // (MainActivity.onTouch{Begin,Move,End}JNI), so it is resolved here but
    // its readiness does not gate the controller. It is OFF by default: with
    // no control file on the card, guest_touch.cpp never calls the guest.
    prepareGuestTouchInput();
    // The hardware touchscreen is a THIRD path: the console's own digitizer,
    // read through libnx, turned into the same guest calls. It is ON by
    // default -- a touchscreen that needs a switch flipped is not a
    // touchscreen -- and it stands down on its own while the file control
    // owns the guest's touch path.
    prepareGuestTouchHardware();
    // Initialize the raw HID subsystem so non-Npad controllers (e.g. Xbox Elite,
    // DualShock 4, DualSense on PC emulators) can be enumerated and read.
    rr3::raw_hid::initRawHid();
    return g_ready;
}

void setGuestInputProgressPath(const char* path) {
    g_progressPath = path;
}

bool guestControllerInputReady() {
    return g_ready;
}

bool connectGuestController(void* jniEnvironment, void* activityObject,
                            int deviceId) {
    if (!g_ready || jniEnvironment == nullptr || g_connectedIssued) {
        return g_connectedIssued;
    }
    void** table = jniTable(jniEnvironment);
    if (table == nullptr || table[167] == nullptr) {
        return false;
    }
    auto newString = reinterpret_cast<void* (*)(void*, const char*)>(table[167]);
    void* name = newString(jniEnvironment, "Nintendo Switch Pro Controller");
    // The description below is NOT the key the guest's profile matcher uses.
    // Measured, not guessed:
    //
    //  * The guest keys a joystick profile on the device DESCRIPTION, and the
    //    sections it looks for are the names in the guest's own
    //    files/.depot/joystick_config.txt.
    //  * The guest logs the description it matched on, and it logs it EMPTY:
    //      "Cannot find description for device:  using default:
    //       [Android Gamepad Extended]"
    //    (seen in every archive under .build/eden-runs, e.g.
    //     20261024-134104-eden-thr-btnA).
    //  * Passing a description that IS a section of that file
    //    ("vendor:3727 product:3") changes nothing: the same empty
    //    description and the same fallback profile are logged
    //    (archive 20261024-142544-eden-desc-axis5).
    //  * The reason is in the guest's own code: ControllerConnectedJNI
    //    (libRealRacing3.so, ELF 0x12aa450) creates the joystick manager
    //    first (0x12aa4dc) and only afterwards hands the name and the
    //    description to the controller (setDeviceInfo, 0x12aa514). The
    //    profile is chosen during the creation, from the manager's own
    //    device description, so the description this port passes arrives
    //    too late to influence it.
    //
    // So the fallback profile is the one that is in force, and it is a
    // complete gamepad profile:
    //
    //   [Android Gamepad Extended]
    //     accel  = button 0 (A) | axis 5 (RT) | button 7 (R2)
    //     brake  = button 2 (X) | axis 4 (LT) | button 6 (L2)
    //     steering = axis 0, steering_left/right = button 8/9
    //
    // and the throttle that drives the car is BUTTON 0 (the A button),
    // measured in 20261024-134104-eden-thr-btnA: with button 0 held the
    // guest's own frames show the car accelerating down the front straight
    // with the exhaust flame lit, and with button 7 (R2) alone the guest
    // draws its own "hold the brake to reverse" message at frame 1991
    // (20261024-135257-eden-thr-btnR2), i.e. the car had stopped.
    //
    // The port therefore keeps its own description: there is no profile for
    // it to select, and the fallback profile already binds every control the
    // port can deliver.
    void* desc = newString(jniEnvironment, "switch-joycon-pair");
    constexpr int kAllButtonFlags =
        1 | 2 | 4 | 8 | 16 | 32 | 64 | 128 | 256 | 512;
    g_connected(jniEnvironment, activityObject, name, desc, deviceId,
                kAllButtonFlags);
    g_connectedIssued = true;
    if (g_progressPath != nullptr) {
        writeGuestBootProgress(g_progressPath, "guest-controller-connected", 72,
                               static_cast<unsigned long long>(deviceId));
    }
    return true;
}

void pumpGuestControllerInput(void* jniEnvironment, void* activityObject,
                              GuestPadHandle* padOpaque, int deviceId) {
    // The touch pump runs BEFORE the controller's early-out: the touch
    // exports are a different set of guest entry points and the control file
    // has to work on its own. It is called from the same frame loop that
    // calls the guest's render entry point, which is the same relationship
    // the guest's own GLView.queueEvent() has on Android.
    pumpGuestTouchInput(jniEnvironment, activityObject);
    // The hardware touchscreen, right after it and on the same thread. The
    // file control owns the guest's touch path while its file is on the
    // card, and the hardware path stands down for it -- so the two never
    // inject in the same frame.
    pumpGuestTouchHardware(jniEnvironment, activityObject);
    serviceHudShortcutTap(jniEnvironment, activityObject, g_frameCounter);
    // The guest's OWN action commands run here, and for the same reason the
    // input is pumped here: this is the frame-loop thread, just before the
    // guest's render call, so the guest's state is consistent and the call
    // is in the same place the port already calls into the guest.
    //
    // It is BEFORE the controller's early-out on purpose. A command is
    // about the GAME, not about the controller, and a command that waits
    // for a controller to be connected is a command that never runs in a
    // run where the port is driving the input itself.
    pumpGuestActions(g_frameCounter);
    if (!g_ready || jniEnvironment == nullptr || padOpaque == nullptr) {
        return;
    }
    auto* pad = static_cast<PadState*>(padOpaque);
    const uint64_t held = padGetButtons(pad);

    // The scripted pad. It exists because a real controller cannot be
    // reproduced inside an emulator, and the experiment needs the steering
    // input to be exactly the same in every run. With no control file on the
    // card this is off and the physical path below is untouched.
    VirtualPadState scripted{};
    const bool scriptedActive = virtualPadForFrame(g_frameCounter, &scripted);

    // THE CLOSED LOOP.
    //
    // The race-state probe reads the guest's own race state out of guest
    // memory (see source/race_state_probe.cpp) and computes the steering the
    // car needs. When it is enabled it is the SINGLE authority for the
    // throttle, the brake and the steering axis: the script and the physical
    // pad are folded into the same state first and then overridden once, so
    // the guest never sees a control change twice in one frame.
    //
    // It is OFF unless the control file
    // sdmc:/switch/rr3-native-rehost/rr3-drive.txt exists and says
    // enable=1, so every other experiment in this tree is unaffected.
    pumpRaceStateProbe(g_frameCounter);

    // THE SEMANTIC UI PROBE.
    //
    // It reads the guest's OWN screen tree, so the port can ask WHERE a
    // button is by the id the guest gives it ("BTN_RACE_NOW") instead of
    // hunting for an accent-coloured blob.  It is pumped HERE, beside the
    // race-state probe, for the same reason: the probe's walk is a graph
    // walk over the guest's objects, and doing that ON DEMAND from the frame
    // loop froze two runs (q23, q24).  The walk runs on its own cadence
    // inside the probe, and the frame loop reads only the cached sample.
    pumpUiControlProbe(g_frameCounter);

    // OPEN A SCREEN BY NAME.
    //
    // The guest's registry holds 59 screens and the guest has its own
    // OpenScreen(mgr, screen, flags) at ELF 0x14a4820.  The port already
    // knows each screen's INSTANCE by name (the probe walks the registry),
    // so the card can name a screen and the port opens it -- CarPurchase,
    // CarCustomisation, Upgrades, Community, MyGarage -- instead of the port
    // hunting for pixels that lead there.
    //
    // This is a CALL INTO the guest, so it is pumped from the input pump,
    // which is the guest's own thread, and it installs the guest's TLS.
    pumpUiScreenOpen(g_frameCounter);
    pumpTimeTrialMode(g_frameCounter);
    // THE SEMANTIC FRONT-END DRIVER IS NOT PUMPED YET.
    //
    // MEASURED 2026-11-09: the driver's ARCHITECTURE is right -- a table
    // keyed by the guest's screen name, one action per screen visit, the
    // look-ahead and the tap state machine reused -- but its TABLE presses
    // ACTION_BTN, which the guest's own .gui files put on the BANNER
    // screens, and CARD_BUTTON, which does not exist in the index at all.
    // The control the event map needs is MAP_EVENT_CARD_BTN.
    //
    // ⇒ Until the table is corrected, the navigation is done by the card
    // file instead, and that is MEASURED to work: rr3-ui.txt asks for
    // MAP_EVENT_CARD_BTN and BTN_RACE, and round v5 reached the race with
    // the normal 7 start lights and 10 race screens.  Turning the driver on
    // with a wrong table would put a second navigator in the same room.
    //
    // TO TURN IT ON: correct the table (tools/gui_index.py has the ids),
    // then delete this call and the note above it.
    // pumpFrontEndDriver(g_frameCounter);

    const bool driving = raceStateDriveEnabled();
    const RaceDriveState& drive = raceDriveState();
    const int mode = g_gamepadMapping.autopilot;

    // THE PHYSICAL CONTROLLER'S STATE, READ BEFORE THE BRANCH.
    //
    // It used to be read INSIDE the physical branch, so the script branch
    // could not ask whether anyone was actually using a controller.  That is
    // the question that decides who owns the car.
    const HidAnalogStickState left = padGetStickPos(pad, 0);
    const HidAnalogStickState right = padGetStickPos(pad, 1);
    auto norm = [](int raw) {
        const float v = static_cast<float>(raw) / 32767.0f;
        return v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
    };

    rr3::gamepad::NpadState physical;
    physical.a = (held & HidNpadButton_A) != 0;
    physical.b = (held & HidNpadButton_B) != 0;
    physical.x = (held & HidNpadButton_X) != 0;
    physical.y = (held & HidNpadButton_Y) != 0;
    physical.l = (held & HidNpadButton_L) != 0;
    physical.r = (held & HidNpadButton_R) != 0;
    physical.zl = (held & HidNpadButton_ZL) != 0;
    physical.zr = (held & HidNpadButton_ZR) != 0;
    physical.minus = (held & HidNpadButton_Minus) != 0;
    physical.plus = (held & HidNpadButton_Plus) != 0;
    physical.left = (held & HidNpadButton_Left) != 0;
    physical.right = (held & HidNpadButton_Right) != 0;
    physical.up = (held & HidNpadButton_Up) != 0;
    physical.down = (held & HidNpadButton_Down) != 0;
    physical.stickL = (held & HidNpadButton_StickL) != 0;
    physical.stickR = (held & HidNpadButton_StickR) != 0;
    physical.lx = norm(left.x);
    physical.ly = norm(left.y);
    physical.rx = norm(right.x);
    physical.ry = norm(right.y);
    // THE TRIGGER VALUE IS THE CALLER'S JOB: the analogue one when the
    // controller has it, the digital one otherwise.
    physical.lt = triggerValue(pad, held, HidNpadButton_ZL, 0);
    physical.rt = triggerValue(pad, held, HidNpadButton_ZR, 1);

    rr3::gamepad::State canonical = rr3::gamepad::canonicalFromNpad(physical);
    const bool startHeld =
        (canonical.buttons & (1u << rr3::gamepad::kInStart)) != 0;
    const bool slSrHeld =
        (held & (HidNpadButton_AnySL | HidNpadButton_AnySR)) != 0;
    const bool npadInUse =
        rr3::gamepad::hasControllerInput(canonical, g_gamepadMapping) ||
        startHeld || slSrHeld;

    // Poll raw HID while the Npad is idle. Probe every 15 frames until a
    // report is available, then poll each frame to catch the next input.
    rr3::raw_hid::RawHidDevice rawDev{};
    rr3::gamepad::NpadState rawPhysical{};
    static bool s_lastRawReport = false;
    const bool rawReport =
        !npadInUse && (s_lastRawReport || g_frameCounter % 15 == 0) &&
        rr3::raw_hid::pollRawHidInput(&rawPhysical, &rawDev);
    s_lastRawReport = rawReport;
    bool rawActive = false;
    if (rawReport) {
        const auto rawCanonical = rr3::gamepad::canonicalFromNpad(rawPhysical);
        rawActive = rr3::gamepad::hasControllerInput(rawCanonical, g_gamepadMapping);
        if (rawActive) {
            canonical = rawCanonical;
        }
    }

    // THE SCRIPT YIELDS TO THE HUMAN.
    //
    // THE DEFECT THIS FIXES, MEASURED 2026-11-04: the script path was "the
    // script drives the guest, the physical pad is ignored entirely while it
    // is active", and the card SHIPS a script (rr3-pad.txt).  So on a console
    // with the shipped package, the player's own controller was DEAD: the
    // script owned every button and every axis and the game could not be
    // played at all.
    //
    // ⇒ The script is an EXPERIMENT TOOL.  It drives the guest when there is
    // nobody else: inside an emulator there is no physical controller, so the
    // script is the only source of input and every experiment keeps working.
    // The moment a physical controller is actually USED -- a stick off its
    // deadzone, a trigger pulled, a button held -- the script stands down and
    // the human drives.
    //
    // "actually used" and not merely "connected": a console with a pad
    // plugged in and left on the table must not steal the input from the
    // experiment, and a pad that is being rested on must not steal it from
    // the script either.
    const bool physicalActive = npadInUse || rawActive;
    const bool scriptDrives = scriptedActive && !physicalActive;
    // What the script asked for, before anything can override it.  The
    // instrument compares this with what the guest actually got.
    const double scriptLeftX = static_cast<double>(scripted.leftX);

    // THE CLOSED LOOP'S OVERRIDES, AND THE MODE THAT DECIDES THEM.
    //
    // The `autopilot` setting used to govern ONLY the physical-controller
    // path, so the script path was overridden by the loop no matter what the
    // setting said: with "autopilot = 0" the port still wrote its own
    // steering into the script's axis and forced its own throttle.  MEASURED
    // 2026-11-04: that is why the human's stick had never been able to reach
    // the car, and why every round so far measured the AUTOPILOT's driving
    // rather than whether the port is playable.
    //
    // ⇒ The mode decides, on BOTH paths:
    //   auto    the loop owns the throttle, the brake and the steering axis
    //   assist  the human wins on every control they are actively using
    //   manual  the port does not touch the car at all
    bool autopilotInjected = false;
    if (driving && mode != rr3::gamepad::kAutopilotManual) {
        autopilotInjected = true;
        if (mode == rr3::gamepad::kAutopilotAssist) {
            // ON THE SCRIPTED PATH THE HUMAN IS THE SCRIPT, so "actively
            // using" means "the script moved it".
            if (scripted.leftX == 0.0f) {
                scripted.leftX = drive.steer;
            }
            if ((scripted.buttons & (1u << kBtnA)) == 0) {
                if (drive.throttle) {
                    scripted.buttons |= (1u << kBtnA);
                } else {
                    scripted.buttons &= ~(1u << kBtnA);
                }
            }
            if ((scripted.buttons & (1u << kBtnX)) == 0) {
                if (drive.brake) {
                    scripted.buttons |= (1u << kBtnX);
                } else {
                    scripted.buttons &= ~(1u << kBtnX);
                }
            }
        } else {
            scripted.leftX = drive.steer;
            // THE THROTTLE IS RELEASABLE.  The recovery has to reverse the car
            // off a barrier, and the guest's own message is "hold the brake to
            // reverse" -- which only reverses when the throttle is LET GO.
            // Holding both was just braking, so the recovery could never free
            // the car: measured on the guest's own controller state, button 0
            // (the throttle) was down in every single frame of the 2026-10-28
            // race and button 2 (the brake) was never pressed at all.
            if (drive.throttle) {
                scripted.buttons |= (1u << kBtnA);
            } else {
                scripted.buttons &= ~(1u << kBtnA);
            }
            if (drive.brake) {
                scripted.buttons |= (1u << kBtnX);
            } else {
                scripted.buttons &= ~(1u << kBtnX);
            }
        }
    }

    if (scriptDrives) {
        // The script drives the guest.  The physical pad is ignored ONLY
        // while nobody is using it (see "THE SCRIPT YIELDS TO THE HUMAN"),
        // so the two can never fight over one button.
        for (int i = 0; i < 15; ++i) {
            const bool pressed = (scripted.buttons >> i) & 1u;
            emitOrdinalButton(jniEnvironment, activityObject, deviceId, i,
                              pressed, &g_lastOrdinal[i]);
        }
        emitAxis(jniEnvironment, activityObject, deviceId, scripted.leftX,
                 kAxisLThumbX, &g_lastLx);
        emitAxis(jniEnvironment, activityObject, deviceId, scripted.leftY,
                 kAxisLThumbY, &g_lastLy);
        emitAxis(jniEnvironment, activityObject, deviceId, scripted.rightX,
                 kAxisRThumbX, &g_lastRx);
        emitAxis(jniEnvironment, activityObject, deviceId, scripted.rightY,
                 kAxisRThumbY, &g_lastRy);
        emitAxis(jniEnvironment, activityObject, deviceId, scripted.leftTrigger,
                 kAxisLTrigger, &g_lastLt);
        emitAxis(jniEnvironment, activityObject, deviceId, scripted.rightTrigger,
                 kAxisRTrigger, &g_lastRt);
        // Feed scripted steering/pedals into NFS19 dynamic chase cam too.
        timeTrialSetLiveSteerInput(scripted.leftX, scripted.rightTrigger, scripted.leftTrigger);
        // THE INSTRUMENT FOR THIS PATH.  It says what the script asked for,
        // what the guest got, whether the closed loop overrode the steering
        // and whether a physical controller took over.  Without it a round
        // whose script drove the guest had no instrument at all.
        logScriptedState(g_frameCounter, scriptLeftX,
                         static_cast<double>(scripted.leftX),
                         scripted.buttons,
                         scriptLeftX != static_cast<double>(scripted.leftX),
                         physicalActive, mode);
    } else {
    // THE PHYSICAL CONTROLLER, THROUGH THE MAPPING.
    //
    //   libnx  ->  canonical inputs  ->  the mapping on the card  ->  the guest
    //
    // The canonical layer exists so the rest of the port never asks "which
    // controller is this?".  A Pro Controller, a DualShock 4 that the
    // console presents as a Pro Controller, and (on a CFW console, through
    // hidretro / dinput_redux) a DualSense or an Xbox pad all arrive as
    // the same canonical inputs, and the mapping file says what each of
    // them does to the guest.
    //
    // The mapping's DEFAULTS are the port's measured behaviour, so with no
    // file on the card this path reproduces what it always did: ZR drove
    // BTN_A and BTN_R2 and the right trigger axis, ZL drove BTN_L2 and the
    // left trigger axis, the left stick click drove BTN_START, the right
    // stick click drove BTN_DPAD_CENTER, and the sticks went across as
    // (x, -y).
    //
    // THE PHYSICAL STATE ITSELF IS READ ABOVE, before the branch, because
    // the script branch has to know whether anyone is using a controller.
    rr3::gamepad::GuestState guest;
    rr3::gamepad::applyMapping(g_gamepadMapping, canonical, &guest);

    // '+' (canonical START) now pauses the game instead of quitting the app:
    // forward it to BTN_START, and on rising edge during a live race also tap
    // the HUD Pause icon (top-left). Pressing Y or '-' (Minus) during a live
    // race taps the HUD Camera icon (top-right) to cycle camera views cleanly.
    const uint32_t canonPressed = canonical.buttons & ~g_prevCanonicalButtons;
    g_prevCanonicalButtons = canonical.buttons;
    const uint64_t npadPressed = held & ~g_prevHeldNpad;
    g_prevHeldNpad = held;
    const platform::SwitchSettings& swCfg = switchPlatformSettings();
    const bool canonStartHeld =
        (canonical.buttons & (1u << rr3::gamepad::kInStart)) != 0;
    if (canonStartHeld) {
        guest.buttons |= (1u << kBtnStart);
    }
    const RaceStateSample& raceNow = raceStateSample();
    const RaceMetricsValueSample& metricsNow = raceMetricsValueSample();
    const bool inRaceNow = raceNow.metricsCount > 0 || raceNow.activeIndex >= 0 ||
                           (metricsNow.ok && metricsNow.vptrOk);
    if (inRaceNow) {
        // Immediately dismiss any lingering RookieChampionship tutorial spotlight
        // (black backdrop + gloved hands + F1 callout) that survived entering a
        // live race scene (e.g. launching Custom Race / TT over an active tutorial).
        pumpTutorialSpotlightGuard(g_frameCounter, true);
    } else {
        pumpTutorialSpotlightGuard(g_frameCounter, false);
        if (guestTutorialSpotlightBlocksBack()) {
            // Suppress Android Back (Switch B) while a mandatory tutorial
            // spotlight is active so the player cannot accidentally pop the
            // screen out from under the spotlight and softlock the hub.
            guest.buttons &= ~(1u << kBtnB);
        }
    }
    if (inRaceNow) {
        // Apply configurable steering deadzone and linearity curve to L-Stick X.
        const float rawSteerX = rawActive ? canonical.sticks[0] : physical.lx;
        guest.axes[kAxisLThumbX] = platform::computeShapedAxis(
            rawSteerX, swCfg.steerDeadzonePct, swCfg.steerCurvePct);

        // Apply in-game custom Switch keymap bindings (supporting Joy-Con Wheel
        // SL/SR triggers and dedicated Manual Sequential Paddle Shifting).
        if (!rawActive) {
            constexpr uint32_t kRaceActionMask =
                (1u << kBtnA) | (1u << kBtnR2) | (1u << kBtnX) | (1u << kBtnL2) |
                (1u << kBtnL1) | (1u << kBtnR1) | (1u << kBtnB) | (1u << kBtnY) |
                (1u << kBtnStart);
            guest.buttons &= ~kRaceActionMask;
            guest.axes[kAxisRTrigger] = 0.0f;
            guest.axes[kAxisLTrigger] = 0.0f;

            auto bindAnalogValue = [&](platform::SwitchBindButton btn) -> float {
                if (btn == platform::SwitchBindButton::ZR) {
                    return triggerValue(pad, held, HidNpadButton_ZR, 1);
                }
                if (btn == platform::SwitchBindButton::ZL) {
                    return triggerValue(pad, held, HidNpadButton_ZL, 0);
                }
                return isSwitchBindHeld(held, btn) ? 1.0f : 0.0f;
            };

            const float thrVal = bindAnalogValue(swCfg.keyThrottle);
            const bool thrDown = isSwitchBindHeld(held, swCfg.keyThrottle);
            if (thrVal > 0.01f) {
                guest.axes[kAxisRTrigger] = thrVal;
            }
            if (thrDown && thrVal >= 0.99f) {
                guest.buttons |= (1u << kBtnA) | (1u << kBtnR2);
            }

            const float brkVal = bindAnalogValue(swCfg.keyBrake);
            const bool brkDown = isSwitchBindHeld(held, swCfg.keyBrake);
            if (brkVal > 0.01f) {
                guest.axes[kAxisLTrigger] = brkVal;
            }
            if (brkDown && brkVal >= 0.99f) {
                guest.buttons |= (1u << kBtnX) | (1u << kBtnL2);
            }

            if (swCfg.manualTransmission) {
                if (isSwitchBindHeld(held, swCfg.keyUpshift)) {
                    guest.buttons |= (1u << kBtnL1);  // joystick_config: upshift = button 4
                }
                if (isSwitchBindHeld(held, swCfg.keyDownshift)) {
                    guest.buttons |= (1u << kBtnR1);  // joystick_config: downshift = button 5
                }
            }
            if (isSwitchBindHeld(held, swCfg.keyRearView)) {
                guest.buttons |= (1u << kBtnB);
            }
            // Do NOT forward kBtnY (button 3 -> joystick_config camera) in-race because
            // the rising-edge HUD camera tap below handles keyCamera / Minus / Y cleanly
            // once per press. Sending BOTH kBtnY AND hud-camera-down double-cycled views!
            if (isSwitchBindHeld(held, swCfg.keyPause)) {
                guest.buttons |= (1u << kBtnStart);
            }

            // Preserve menu Confirm (A) and Back (B) on pause / post-race overlays
            // whenever those physical buttons are not explicitly reassigned to a
            // conflicting driving action.
            auto isAssignedToOther = [&](platform::SwitchBindButton btn,
                                         bool allowThrottle, bool allowRear) {
                if (!allowThrottle && swCfg.keyThrottle == btn) return true;
                if (swCfg.keyBrake == btn) return true;
                if (swCfg.manualTransmission &&
                    (swCfg.keyUpshift == btn || swCfg.keyDownshift == btn))
                    return true;
                if (swCfg.keyCamera == btn) return true;
                if (!allowRear && swCfg.keyRearView == btn) return true;
                if (swCfg.keyPause == btn) return true;
                return false;
            };
            if ((held & HidNpadButton_A) != 0 &&
                !isAssignedToOther(platform::SwitchBindButton::A, true, false)) {
                guest.buttons |= (1u << kBtnA);
            }
            if ((held & HidNpadButton_B) != 0 &&
                !isAssignedToOther(platform::SwitchBindButton::B, false, true)) {
                guest.buttons |= (1u << kBtnB);
            }
        } else {
            // Raw HID USB controller path: always clear L1/R1 so they never trigger
            // unintended rear_view/camera or stray shifts, then map R1->upshift (button 4)
            // and L1->downshift (button 5) when manual transmission is enabled.
            guest.buttons &= ~((1u << kBtnL1) | (1u << kBtnR1));
            if (swCfg.manualTransmission) {
                if ((canonical.buttons & (1u << rr3::gamepad::kInR1)) != 0) {
                    guest.buttons |= (1u << kBtnL1);  // joystick_config: upshift = button 4
                }
                if ((canonical.buttons & (1u << rr3::gamepad::kInL1)) != 0) {
                    guest.buttons |= (1u << kBtnR1);  // joystick_config: downshift = button 5
                }
            }
        }

        // Right-Stick Y linear analog throttle (UP) and brake (DOWN), in-race only.
        // Note: canonicalFromNpad negates Y so canonical.sticks[3] is DOWN-positive;
        // negating back yields UP = +1.0 (throttle) and DOWN = -1.0 (brake).
        if (swCfg.rightStickPedal) {
            const float ryUp = -canonical.sticks[3];
            float rsThr = 0.0f;
            float rsBrk = 0.0f;
            platform::computeRightStickPedals(ryUp, swCfg.steerDeadzonePct,
                                              &rsThr, &rsBrk);
            if (rsThr > guest.axes[kAxisRTrigger]) {
                guest.axes[kAxisRTrigger] = rsThr;
            }
            if (rsBrk > guest.axes[kAxisLTrigger]) {
                guest.axes[kAxisLTrigger] = rsBrk;
            }
            guest.axes[kAxisRThumbY] = 0.0f;
        }
    }
    {
        // Pre-race "Driver Assists / 车手辅助" popup (DriverAssists.gui) is a
        // touch-driven dialog whose orange "OK / 确定" button sits at (633, 578)
        // in 1280x720 view coordinates. Allow gamepad A / B / ZR to dismiss it
        // cleanly without blocking mid-race controls once dismissed.
        static bool s_assistsTracked = false;
        static double s_assistsOpenProgress = 0.0;
        static bool s_assistsTapped = false;
        static uint32_t s_assistsTapDraws = 0;
        static uint32_t s_assistsLastDraws = 0;
        static unsigned s_assistsStallFrames = 0;
        static bool s_assistsWasStalled = false;

        const bool assistsActive = guestDriverAssistsPopupActive();
        if (!inRaceNow && assistsActive) {
            clearGuestDriverAssistsPopup();
            s_assistsTracked = false;
            s_assistsTapped = false;
        } else if (inRaceNow && assistsActive) {
            const double curProgress =
                (raceNow.metricsFound && raceNow.activeIndex >= 0 &&
                 raceNow.activeIndex < raceNow.metricsCount)
                    ? raceNow.metrics[raceNow.activeIndex].progress
                    : 0.0;
            const float curTimeF =
                (raceNow.metricsFound && raceNow.activeIndex >= 0 &&
                 raceNow.activeIndex < raceNow.metricsCount)
                    ? raceNow.metrics[raceNow.activeIndex].totalTimeF
                    : 0.0f;
            const uint32_t curDraws = guestViewGlStats().drawElements;
            if (!s_assistsTracked) {
                s_assistsTracked = true;
                s_assistsOpenProgress = curProgress;
                s_assistsTapped = false;
                s_assistsTapDraws = curDraws;
                s_assistsLastDraws = curDraws;
                s_assistsStallFrames = 0;
                s_assistsWasStalled = false;
            } else {
                if (curDraws == s_assistsLastDraws) {
                    if (s_assistsStallFrames < 60u) {
                        ++s_assistsStallFrames;
                    }
                    if (s_assistsStallFrames >= 6u) {
                        s_assistsWasStalled = true;
                    }
                } else {
                    s_assistsStallFrames = 0;
                }
                s_assistsLastDraws = curDraws;
            }
            const double progDelta = curProgress - s_assistsOpenProgress;
            const bool raceAdvanced =
                curTimeF > 0.1f || progDelta > 5.0 || progDelta < -5.0;
            const bool resumedAfterTap =
                s_assistsTapped && s_assistsWasStalled &&
                curDraws > s_assistsTapDraws + 50u;
            if (raceAdvanced || resumedAfterTap) {
                clearGuestDriverAssistsPopup();
                s_assistsTracked = false;
                s_assistsTapped = false;
            } else {
                constexpr uint32_t kAssistsDismissButtons =
                    (1u << rr3::gamepad::kInA) | (1u << rr3::gamepad::kInB) |
                    (1u << rr3::gamepad::kInR2);
                const bool srAssistsDismiss = (npadPressed & HidNpadButton_AnySR) != 0;
                if ((canonPressed & kAssistsDismissButtons) != 0 || srAssistsDismiss) {
                    triggerHudShortcutTap(jniEnvironment, activityObject,
                                          g_frameCounter, 633, 578,
                                          "hud-assists-ok");
                    s_assistsTapped = true;
                    s_assistsTapDraws = curDraws;
                    // Suppress A/B button pass-through on this rising edge so
                    // the dialog closes cleanly without triggering unintended
                    // menu/back actions underneath.
                    guest.buttons &= ~((1u << kBtnA) | (1u << kBtnB));
                }
            }
        } else {
            s_assistsTracked = false;
            s_assistsTapped = false;
        }
    }
    if (inRaceNow) {
        // Prevent RR3's native ControllerManager (joystick_config: camera = button 3)
        // from firing a SECOND camera cycle alongside hud-camera-down on Y / Triangle!
        guest.buttons &= ~(1u << kBtnY);
        const bool camEdge =
            rawActive
                ? ((canonPressed & ((1u << rr3::gamepad::kInY) |
                                    (1u << rr3::gamepad::kInSelect))) != 0)
                : (isSwitchBindHeld(npadPressed, swCfg.keyCamera) ||
                   ((npadPressed & HidNpadButton_Minus) != 0 &&
                    (held & (HidNpadButton_L | HidNpadButton_R)) == 0 &&
                    swCfg.keyThrottle != platform::SwitchBindButton::Minus &&
                    swCfg.keyBrake != platform::SwitchBindButton::Minus &&
                    swCfg.keyUpshift != platform::SwitchBindButton::Minus &&
                    swCfg.keyDownshift != platform::SwitchBindButton::Minus &&
                    swCfg.keyPause != platform::SwitchBindButton::Minus));
        const bool pauseEdge =
            rawActive
                ? ((canonPressed & (1u << rr3::gamepad::kInStart)) != 0)
                : isSwitchBindHeld(npadPressed, swCfg.keyPause);
        if (camEdge) {
            triggerHudShortcutTap(jniEnvironment, activityObject, g_frameCounter,
                                  1240, 26, "hud-camera-down");
        } else if (pauseEdge) {
            triggerHudShortcutTap(jniEnvironment, activityObject, g_frameCounter,
                                  25, 25, "hud-pause-down");
        }
    }

    // Switch SixAxis Gyro Steering (zero-drift gravity tilt).
    // Never forward raw Switch SixAxis gravity into RR3's Android Input_updateAccelValues:
    // Switch axes put gravity onto Y (-9.81 m/s^2) while RR3's default Tilt A/B steering
    // reads [InputMgr+4] and ADDS it directly onto joystick steering (libRealRacing3.so
    // 0x115c300 / 0x115c380), causing persistent rightward pull even when gyroEnabled is OFF.
    // When gyroEnabled is ON, sampleSwitchGyro() already computes calibrated, deadzoned,
    // orientation-mapped steering and writes kAxisLThumbX cleanly.
    {
        static bool s_prevInRaceForGyro = false;
        static bool s_prevGyroEnabled = false;
        const bool gyroNow = switchPlatformSettings().gyroEnabled;
        if ((inRaceNow && !s_prevInRaceForGyro) || (gyroNow && !s_prevGyroEnabled)) {
            resetSwitchGyroNeutral();
        }
        s_prevInRaceForGyro = inRaceNow;
        s_prevGyroEnabled = gyroNow;

        float gyroSteer = 0.0f;
        if (gyroNow && sampleSwitchGyro(pad, &gyroSteer, nullptr, nullptr, nullptr)) {
            if (inRaceNow && std::fabs(guest.axes[kAxisLThumbX]) < 0.14f) {
                guest.axes[kAxisLThumbX] = gyroSteer;
            }
        }
    }

    // Telemetry-driven Switch HD Rumble (collisions, curbs, braking, road hum).
    {
        static bool s_hasPrevCarPos = false;
        static int32_t s_prevCarX = 0;
        static int32_t s_prevCarY = 0;
        static int32_t s_prevCarZ = 0;
        static float s_prevSpeedNorm = 0.0f;

        if (inRaceNow && !guestDriverAssistsPopupActive()) {
            float speedNorm = 0.0f;
            float offTrackNorm = 0.0f;
            if (raceNow.metricsFound && raceNow.activeIndex >= 0 &&
                raceNow.activeIndex < raceNow.metricsCount) {
                const RaceMetricsSample& m =
                    raceNow.metrics[raceNow.activeIndex];
                double metresPerFrame = 0.0;
                if (m.positionPlausible) {
                    if (s_hasPrevCarPos) {
                        const double dx =
                            static_cast<double>(m.carX - s_prevCarX) / 256.0;
                        const double dy =
                            static_cast<double>(m.carY - s_prevCarY) / 256.0;
                        const double dz =
                            static_cast<double>(m.carZ - s_prevCarZ) / 256.0;
                        metresPerFrame =
                            std::sqrt(dx * dx + dy * dy + dz * dz);
                    }
                    s_prevCarX = m.carX;
                    s_prevCarY = m.carY;
                    s_prevCarZ = m.carZ;
                    s_hasPrevCarPos = true;
                } else {
                    s_hasPrevCarPos = false;
                    // progressRate is in RR3 1/256-metre units per frame.
                    metresPerFrame = std::fabs(m.progressRate) / 256.0;
                }
                // Typical top race speed ~95 m/s => ~1.60 m per 60 Hz frame.
                speedNorm = platform::clampFloat(
                    static_cast<float>(metresPerFrame / 1.60), 0.0f, 1.0f);

                const double lat = (m.racingResidual >= 0.0)
                                       ? m.racingResidual
                                       : m.projDistance;
                if (lat > 4.5 && lat < 35.0) {
                    offTrackNorm = platform::clampFloat(
                        static_cast<float>((lat - 4.5) / 6.0), 0.0f, 1.0f);
                }
            } else {
                s_hasPrevCarPos = false;
            }
            // v0.88.0: Feed live FMC surface contact (gravel / dirt / grass / kerb)
            // directly into Switch HD Rumble for authentic road-texture & kerb tactile feel.
            {
                const float liveLoose = timeTrialLiveLooseFraction();
                const bool liveKerb = timeTrialLiveOnKerb();
                const float fmcRumble =
                    liveKerb ? std::max(0.75f, liveLoose) : (liveLoose * 0.85f);
                if (fmcRumble > offTrackNorm) {
                    offTrackNorm = platform::clampFloat(fmcRumble, 0.0f, 1.0f);
                }
            }

            float decelSpike = 0.0f;
            if (s_prevSpeedNorm > 0.28f &&
                (s_prevSpeedNorm - speedNorm) > 0.18f) {
                decelSpike = platform::clampFloat(
                    (s_prevSpeedNorm - speedNorm) * 2.4f, 0.0f, 1.0f);
            }
            s_prevSpeedNorm = speedNorm;

            const float brakeIn =
                (guest.axes[kAxisLTrigger] > 0.10f)
                    ? guest.axes[kAxisLTrigger]
                    : (((guest.buttons & (1u << kBtnX)) != 0) ? 1.0f : 0.0f);
            const float throttleIn =
                (guest.axes[kAxisRTrigger] > 0.10f)
                    ? guest.axes[kAxisRTrigger]
                    : (((guest.buttons & (1u << kBtnA)) != 0) ? 1.0f : 0.0f);

            updateSwitchRumble(pad, true, false, speedNorm, decelSpike,
                               offTrackNorm, brakeIn, throttleIn,
                               g_frameCounter);
        } else {
            s_hasPrevCarPos = false;
            s_prevSpeedNorm = 0.0f;
            updateSwitchRumble(pad, false, false, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                               g_frameCounter);
        }
        // Always feed live steering/pedals to the NFS 2015 Dynamic Chase Camera
        // whenever in-race (never freeze inputs behind DriverAssists popup state).
        if (inRaceNow) {
            const float liveBrk =
                (guest.axes[kAxisLTrigger] > 0.10f)
                    ? guest.axes[kAxisLTrigger]
                    : (((guest.buttons & (1u << kBtnX)) != 0) ? 1.0f : 0.0f);
            const float liveThr =
                (guest.axes[kAxisRTrigger] > 0.10f)
                    ? guest.axes[kAxisRTrigger]
                    : (((guest.buttons & (1u << kBtnA)) != 0) ? 1.0f : 0.0f);
            timeTrialSetLiveSteerInput(guest.axes[kAxisLThumbX], liveThr, liveBrk);
        } else {
            timeTrialSetLiveSteerInput(0.0f, 0.0f, 0.0f);
        }
    }

    // THE CLOSED LOOP'S OVERRIDES, IN GUEST SPACE.
    //
    // WHO OWNS THE CAR IS THE MAPPING FILE'S DECISION:
    //
    //   auto   the port's own loop owns the throttle, the brake and the
    //          steering axis -- the behaviour that was measured to make the
    //          car drive;
    //   assist the HUMAN owns every control they are touching, and the loop
    //          fills in only the ones they are leaving alone;
    //   manual the port does not touch the car at all.
    //
    // In "auto" the loop's throttle is forced ON while it is driving, which
    // is what the port has always done on this path; the scripted path
    // above is the one that can release it.
    bool loopOwnsSteer = false;
    bool loopOwnsThrottle = false;
    bool loopOwnsBrake = false;
    if (driving && mode != rr3::gamepad::kAutopilotManual) {
        if (mode == rr3::gamepad::kAutopilotAssist) {
            // The human wins on every control they are actively using
            // (including right-stick linear throttle/brake and gyro steering).
            loopOwnsSteer = std::fabs(guest.axes[kAxisLThumbX]) <= 0.02f;
            loopOwnsThrottle =
                (guest.buttons & (1u << kBtnA)) == 0 &&
                guest.axes[kAxisRTrigger] <= 0.02f;
            loopOwnsBrake =
                (guest.buttons & (1u << kBtnX)) == 0 &&
                guest.axes[kAxisLTrigger] <= 0.02f;
        } else {
            // kAutopilotAuto: the loop owns the car.
            loopOwnsSteer = true;
            loopOwnsThrottle = true;
            loopOwnsBrake = true;
        }
    }
    autopilotInjected = (loopOwnsSteer || loopOwnsThrottle || loopOwnsBrake);
    if (loopOwnsSteer) {
        guest.axes[kAxisLThumbX] = drive.steer;
    }
    if (loopOwnsThrottle) {
        if (drive.throttle) {
            guest.buttons |= (1u << kBtnA);
        } else {
            guest.buttons &= ~(1u << kBtnA);
        }
    }
    if (loopOwnsBrake) {
        if (drive.brake) {
            guest.buttons |= (1u << kBtnX);
        } else {
            guest.buttons &= ~(1u << kBtnX);
        }
    }

    // THE GUEST SEES ONE STATE PER FRAME.
    for (int i = 0; i < 15; ++i) {
        const bool pressed = ((guest.buttons >> i) & 1u) != 0;
        emitOrdinalButton(jniEnvironment, activityObject, deviceId, i, pressed,
                          &g_lastOrdinal[i]);
    }
    emitAxis(jniEnvironment, activityObject, deviceId, guest.axes[kAxisLThumbX],
             kAxisLThumbX, &g_lastLx);
    emitAxis(jniEnvironment, activityObject, deviceId, guest.axes[kAxisLThumbY],
             kAxisLThumbY, &g_lastLy);
    emitAxis(jniEnvironment, activityObject, deviceId, guest.axes[kAxisRThumbX],
             kAxisRThumbX, &g_lastRx);
    emitAxis(jniEnvironment, activityObject, deviceId, guest.axes[kAxisRThumbY],
             kAxisRThumbY, &g_lastRy);
    emitAxis(jniEnvironment, activityObject, deviceId, guest.axes[kAxisLTrigger],
             kAxisLTrigger, &g_lastLt);
    emitAxis(jniEnvironment, activityObject, deviceId, guest.axes[kAxisRTrigger],
             kAxisRTrigger, &g_lastRt);
    if (rr3::gfxPerCallLog()) {
        logGamepadState(g_frameCounter, canonical, guest, driving, mode);
        logTriggerState(g_frameCounter, pad, held);
        if (!npadInUse) {
            rr3::raw_hid::logRawHidState(g_frameCounter, rawReport ? &rawDev : nullptr, &rawPhysical);
            rr3::raw_hid::logRawHidInventory(g_frameCounter);
        }
    }
    }

    // Npad heartbeat diagnostic: reports connection, seen press, buttons, sticks, autopilot
    {
        rr3::gamepad::NpadSlotSnapshot slotSnapshot{};
        slotSnapshot.slot = 0;
        const u32 npadStyle = padGetStyleSet(pad);
        slotSnapshot.connected = (npadStyle != 0);
        slotSnapshot.styleSet = npadStyle;
        slotSnapshot.buttons = held;
        slotSnapshot.lx = physical.lx;
        slotSnapshot.ly = physical.ly;
        slotSnapshot.rx = physical.rx;
        slotSnapshot.ry = physical.ry;
        slotSnapshot.lt = physical.lt;
        slotSnapshot.rt = physical.rt;
        static bool s_npadEverPressed = false;
        s_npadEverPressed |= rr3::gamepad::isNpadSlotActive(slotSnapshot);
        slotSnapshot.everPressed = s_npadEverPressed;
        slotSnapshot.autopilotInjected = autopilotInjected;
        logNpadHeartbeat(g_frameCounter, slotSnapshot);
    }

    ++g_frameCounter;
    // The read-back of the guest's own gamepad state. It is rate limited on
    // the far side, so calling it every frame costs one cheap check.
    probeGuestInputDoors(g_frameCounter, &g_pushed,
                          reinterpret_cast<uintptr_t>(g_setJoystick));
}

} // namespace rr3
