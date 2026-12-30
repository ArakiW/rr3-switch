// A HOST-SIDE test for the pure touch conversion.
//
// WHY A SEPARATE PROGRAM. The interesting part of the hardware touch path --
// the pointer id, the stale-pointer release, the coordinate mapping -- is pure
// arithmetic on a handful of samples, and pure arithmetic can be PROVED
// without a touchscreen, without the guest and without a Switch. The
// conversion deliberately lives in a header that depends on neither libnx nor
// JNI (native-switch/include/rr3/guest_touch_convert.hpp) so that this file
// can include it unchanged and run as an ordinary program.
//
// Compiled and run by native-switch/tests/test_guest_touch_hw.py with the
// HOST compiler. It is NOT part of the NRO: the Makefile's SOURCES list does
// not include the tests directory.
//
// The exit code is the verdict: 0 when every check passed, 1 otherwise, and
// every failure is printed with the file and line that made it.

#include "rr3/guest_touch_convert.hpp"
#include "rr3/gfx_backend.hpp"

#include <cstdio>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const char* what, int line) {
    ++g_checks;
    if (condition) {
        std::printf("ok   %s\n", what);
        return;
    }
    std::printf("FAIL line %d: %s\n", line, what);
    ++g_failures;
}

#define CHECK(cond, what) check((cond), (what), __LINE__)

using rr3::kTouchEventCapacity;
using rr3::rr3PlanTouchFrame;
using rr3::TouchAction;
using rr3::TouchEvent;
using rr3::TouchGuestState;
using rr3::TouchMapping;
using rr3::TouchSample;
using rr3::TouchTracker;

// The Switch's digitizer and the guest's view are both 1280x720.
const TouchMapping kIdentity{1280, 720, 1280, 720};
// A digitizer that is half the guest's view, to prove the mapping is a
// mapping and not an accident of the arithmetic.
const TouchMapping kHalved{640, 360, 1280, 720};

TouchSample sample(int x, int y, unsigned int finger, bool start, bool end) {
    TouchSample s{};
    s.rawX = x;
    s.rawY = y;
    s.finger = finger;
    s.start = start;
    s.end = end;
    return s;
}

// CASE 1: the first press of a run.
//
// The guest's touch object SHIPS with down=1 and x=y=-1, and the guest's
// engine stores a new point ONLY when no finger is down. So the stale
// pointer has to be released BEFORE the press, and the release has to come
// first in the event list.
void caseFirstPressReleasesTheStalePointer() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = true;
    guest.pointerId = 0;
    guest.x = -1;
    guest.y = -1;

    TouchSample samples[1];
    samples[0] = sample(640, 360, 0u, true, false);

    TouchEvent events[kTouchEventCapacity];
    const int produced =
        rr3PlanTouchFrame(samples, 1, &tracker, guest, kIdentity, false, events,
                          kTouchEventCapacity);

    CHECK(produced == 2, "the first press produces two events");
    CHECK(produced >= 1 && events[0].action == TouchAction::Release,
          "the stale pointer is released FIRST");
    CHECK(produced >= 1 && events[0].pointerId == 0,
          "the release carries the GUEST's pointer id");
    CHECK(produced >= 1 && events[0].x == -1 && events[0].y == -1,
          "the release carries the GUEST's coordinates");
    CHECK(produced >= 1 && events[0].last == false,
          "the stale release is not the last pointer (last=false)");
    CHECK(produced >= 2 && events[1].action == TouchAction::Begin,
          "the press follows the release");
    CHECK(produced >= 2 && events[1].pointerId == 0,
          "the press carries the digitizer's finger id");
    CHECK(produced >= 2 && events[1].x == 640 && events[1].y == 360,
          "the press carries the guest's view pixels");
    CHECK(tracker.down, "the tracker holds the finger");
    CHECK(tracker.pointerId == 0, "the tracker holds the pointer id");
    CHECK(tracker.x == 640 && tracker.y == 360, "the tracker holds the position");
}

// CASE 2: a press with no stale pointer produces exactly one event.
void casePressWithoutAStalePointer() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    TouchSample samples[1];
    samples[0] = sample(100, 200, 3u, true, false);

    TouchEvent events[kTouchEventCapacity];
    const int produced =
        rr3PlanTouchFrame(samples, 1, &tracker, guest, kIdentity, false, events,
                          kTouchEventCapacity);

    CHECK(produced == 1, "a press with no stale pointer produces one event");
    CHECK(produced >= 1 && events[0].action == TouchAction::Begin,
          "and that event is the press");
    CHECK(produced >= 1 && events[0].pointerId == 3,
          "the pointer id is the digitizer's finger id");
    CHECK(tracker.down && tracker.finger == 3u,
          "the tracker holds that finger");
}

// CASE 3: the move. Only a MOVED finger moves.
void caseMove() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    TouchSample samples[1];
    samples[0] = sample(640, 360, 0u, true, false);
    TouchEvent events[kTouchEventCapacity];
    rr3PlanTouchFrame(samples, 1, &tracker, guest, kIdentity, false, events,
                      kTouchEventCapacity);

    TouchSample still[1];
    still[0] = sample(640, 360, 0u, false, false);
    int produced =
        rr3PlanTouchFrame(still, 1, &tracker, guest, kIdentity, false, events,
                          kTouchEventCapacity);
    CHECK(produced == 0, "a finger that did not move produces nothing");

    TouchSample moved[1];
    moved[0] = sample(641, 360, 0u, false, false);
    produced = rr3PlanTouchFrame(moved, 1, &tracker, guest, kIdentity, false,
                                  events, kTouchEventCapacity);
    CHECK(produced == 1, "a finger that moved produces one event");
    CHECK(produced >= 1 && events[0].action == TouchAction::Move,
          "and that event is the move");
    CHECK(produced >= 1 && events[0].pointerId == 0,
          "the move carries the SAME pointer id as the press");
    CHECK(produced >= 1 && events[0].x == 641 && events[0].y == 360,
          "the move carries the new position");
    CHECK(tracker.x == 641, "the tracker follows the finger");
}

// CASE 4: the lift.
void caseLift() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    TouchSample down[1];
    down[0] = sample(640, 360, 0u, true, false);
    TouchEvent events[kTouchEventCapacity];
    rr3PlanTouchFrame(down, 1, &tracker, guest, kIdentity, false, events,
                      kTouchEventCapacity);

    TouchSample up[1];
    up[0] = sample(641, 360, 0u, false, true);
    const int produced =
        rr3PlanTouchFrame(up, 1, &tracker, guest, kIdentity, false, events,
                          kTouchEventCapacity);
    CHECK(produced == 1, "the lift produces one event");
    CHECK(produced >= 1 && events[0].action == TouchAction::End,
          "and that event is the lift");
    CHECK(produced >= 1 && events[0].pointerId == 0,
          "the lift carries the SAME pointer id as the press");
    CHECK(produced >= 1 && events[0].x == 641 && events[0].y == 360,
          "the lift carries the position the finger lifted at");
    CHECK(produced >= 1 && events[0].last == true,
          "the lift is the last pointer (last=true), like Android's ACTION_UP");
    CHECK(!tracker.down, "the tracker lets go");

    // Nothing after the lift.
    const int after =
        rr3PlanTouchFrame(nullptr, 0, &tracker, guest, kIdentity, false,
                          events, kTouchEventCapacity);
    CHECK(after == 0, "nothing happens after the lift");
}

// CASE 5: the mapping is a mapping. A half-size digitizer is scaled.
void caseMapping() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    TouchSample samples[1];
    samples[0] = sample(320, 180, 0u, true, false);
    TouchEvent events[kTouchEventCapacity];
    rr3PlanTouchFrame(samples, 1, &tracker, guest, kHalved, false, events,
                      kTouchEventCapacity);
    CHECK(tracker.x == 640 && tracker.y == 360,
          "a 640x360 digitizer is scaled to the guest's 1280x720 view");

    // And the identity mapping really is the identity.
    TouchTracker identityTracker{};
    TouchSample identitySamples[1];
    identitySamples[0] = sample(1234, 567, 0u, true, false);
    rr3PlanTouchFrame(identitySamples, 1, &identityTracker, guest, kIdentity,
                      false, events, kTouchEventCapacity);
    CHECK(identityTracker.x == 1234 && identityTracker.y == 567,
          "the 1280x720 mapping is the identity");

    // Out of range is clamped into the view.
    TouchTracker clampTracker{};
    TouchSample clamped[1];
    clamped[0] = sample(9999, 9999, 0u, true, false);
    rr3PlanTouchFrame(clamped, 1, &clampTracker, guest, kIdentity, false, events,
                      kTouchEventCapacity);
    CHECK(clampTracker.x == 1279 && clampTracker.y == 719,
          "a coordinate past the view is clamped to the view's last pixel");
}

// CASE 6: the finger vanishes between frames without an End sample. The
// guest must still be told the finger is gone, or a button stays held.
void caseVanishingFinger() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    TouchSample down[1];
    down[0] = sample(640, 360, 0u, true, false);
    TouchEvent events[kTouchEventCapacity];
    rr3PlanTouchFrame(down, 1, &tracker, guest, kIdentity, false, events,
                      kTouchEventCapacity);

    const int produced =
        rr3PlanTouchFrame(nullptr, 0, &tracker, guest, kIdentity, false, events,
                          kTouchEventCapacity);
    CHECK(produced == 1, "a finger that vanishes produces a lift");
    CHECK(produced >= 1 && events[0].action == TouchAction::End,
          "and that event is the lift");
    CHECK(produced >= 1 && events[0].x == 640 && events[0].y == 360,
          "the lift carries the last known position");
    CHECK(!tracker.down, "the tracker lets go");
}

// CASE 7: a finger that lands and lifts inside one frame still gets a press
// and a release, or a tap would be invisible.
void caseTapInOneFrame() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    TouchSample samples[1];
    samples[0] = sample(640, 360, 0u, true, true);
    TouchEvent events[kTouchEventCapacity];
    const int produced =
        rr3PlanTouchFrame(samples, 1, &tracker, guest, kIdentity, false, events,
                          kTouchEventCapacity);
    CHECK(produced == 2, "a tap produces a press and a lift");
    CHECK(produced >= 1 && events[0].action == TouchAction::Begin,
          "the press comes first");
    CHECK(produced >= 2 && events[1].action == TouchAction::End,
          "the lift comes second");
    CHECK(!tracker.down, "the tracker lets go after the tap");
}

// CASE 8: the file control owns the guest's touch path. The hardware path
// must not press into a scripted gesture; it may only let go of what it
// holds.
void caseSuspended() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    TouchSample down[1];
    down[0] = sample(640, 360, 0u, true, false);
    TouchEvent events[kTouchEventCapacity];
    rr3PlanTouchFrame(down, 1, &tracker, guest, kIdentity, false, events,
                      kTouchEventCapacity);
    CHECK(tracker.down, "the tracker holds the finger before the suspension");

    TouchSample still[1];
    still[0] = sample(640, 360, 0u, false, false);
    const int produced =
        rr3PlanTouchFrame(still, 1, &tracker, guest, kIdentity, true, events,
                          kTouchEventCapacity);
    CHECK(produced == 1, "a suspended frame only lets the finger go");
    CHECK(produced >= 1 && events[0].action == TouchAction::End,
          "and that event is the lift");
    CHECK(!tracker.down, "the tracker lets go");

    // And while suspended, a NEW finger is not pressed at all.
    TouchSample again[1];
    again[0] = sample(700, 400, 0u, true, false);
    const int pressed =
        rr3PlanTouchFrame(again, 1, &tracker, guest, kIdentity, true, events,
                          kTouchEventCapacity);
    CHECK(pressed == 0, "a suspended frame never presses");
    CHECK(!tracker.down, "and the tracker stays free");
}

// CASE 9: multi-touch two-finger pan (Photo Mode camera pan & vinyl pinch).
// RR3's native touch engine (0x13b90fc) stores all simultaneous touches in a
// std::vector<TouchPoint>, so both fingers must be tracked concurrently with
// distinct pointerIds, NO spurious stale Release when finger 2 lands, and
// last=false on ACTION_POINTER_UP until the very last finger lifts.
void casePhotoModeTwoFingerPan() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    // Frame 1: finger 0 lands.
    TouchSample f1[1];
    f1[0] = sample(400, 360, 0u, true, false);
    TouchEvent events[kTouchEventCapacity];
    int produced = rr3PlanTouchFrame(f1, 1, &tracker, guest, kIdentity, false,
                                     events, kTouchEventCapacity);
    CHECK(produced == 1 && events[0].action == TouchAction::Begin &&
              events[0].pointerId == 0,
          "finger 0 presses cleanly");
    CHECK(tracker.activeCount == 1 && tracker.down,
          "tracker records 1 active finger");

    // Guest legacy mirror now reports down=1 for finger 0.
    guest.down = true;
    guest.pointerId = 0;
    guest.x = 400;
    guest.y = 360;

    // Frame 2: finger 1 lands while finger 0 stays held (2-finger pan begins).
    TouchSample f2[2];
    f2[0] = sample(400, 360, 0u, false, false);
    f2[1] = sample(800, 360, 1u, true, false);
    produced = rr3PlanTouchFrame(f2, 2, &tracker, guest, kIdentity, false,
                                 events, kTouchEventCapacity);
    CHECK(produced == 1,
          "second finger emits exactly one Begin (no spurious stale Release)");
    CHECK(produced == 1 && events[0].action == TouchAction::Begin &&
              events[0].pointerId == 1 && events[0].x == 800 &&
              events[0].y == 360,
          "second finger carries its own pointerId and coordinates");
    CHECK(tracker.activeCount == 2 && tracker.down,
          "tracker holds both fingers simultaneously");

    // Frame 3: both fingers pan right simultaneously (+40 px).
    TouchSample f3[2];
    f3[0] = sample(440, 360, 0u, false, false);
    f3[1] = sample(840, 360, 1u, false, false);
    produced = rr3PlanTouchFrame(f3, 2, &tracker, guest, kIdentity, false,
                                 events, kTouchEventCapacity);
    CHECK(produced == 2, "two-finger pan emits two Move events in one frame");
    CHECK(produced == 2 && events[0].action == TouchAction::Move &&
              events[0].pointerId == 0 && events[0].x == 440,
          "finger 0 moves with pointerId 0");
    CHECK(produced == 2 && events[1].action == TouchAction::Move &&
              events[1].pointerId == 1 && events[1].x == 840,
          "finger 1 moves with pointerId 1");

    // Frame 4: finger 1 lifts while finger 0 stays held -> last MUST be false!
    TouchSample f4[2];
    f4[0] = sample(440, 360, 0u, false, false);
    f4[1] = sample(840, 360, 1u, false, true);
    produced = rr3PlanTouchFrame(f4, 2, &tracker, guest, kIdentity, false,
                                 events, kTouchEventCapacity);
    CHECK(produced == 1 && events[0].action == TouchAction::End &&
              events[0].pointerId == 1 && events[0].last == false,
          "lifting one of two fingers sets last=false (ACTION_POINTER_UP)");
    CHECK(tracker.activeCount == 1 && tracker.down && tracker.pointerId == 0,
          "finger 0 remains active after finger 1 lifts");

    // Frame 5: final finger 0 lifts -> last MUST be true!
    TouchSample f5[1];
    f5[0] = sample(440, 360, 0u, false, true);
    produced = rr3PlanTouchFrame(f5, 1, &tracker, guest, kIdentity, false,
                                 events, kTouchEventCapacity);
    CHECK(produced == 1 && events[0].action == TouchAction::End &&
              events[0].pointerId == 0 && events[0].last == true,
          "lifting the final finger sets last=true (ACTION_UP)");
    CHECK(tracker.activeCount == 0 && !tracker.down,
          "tracker is completely clear after final lift");

    // Same-frame two-finger land & two-finger lift (with initial stale pointer)
    TouchTracker t2{};
    TouchGuestState stale{};
    stale.down = true;
    stale.pointerId = 0;
    stale.x = -1;
    stale.y = -1;
    TouchSample bothDown[2];
    bothDown[0] = sample(300, 300, 2u, true, false);
    bothDown[1] = sample(900, 300, 3u, true, false);
    produced = rr3PlanTouchFrame(bothDown, 2, &t2, stale, kIdentity, false,
                                 events, kTouchEventCapacity);
    CHECK(produced == 3 && events[0].action == TouchAction::Release &&
              events[1].action == TouchAction::Begin &&
              events[2].action == TouchAction::Begin,
          "two simultaneous landing fingers emit 1 stale Release + 2 Begins");
    // Suspend with 2 active fingers: first End has last=false, second has last=true.
    produced = rr3PlanTouchFrame(bothDown, 2, &t2, stale, kIdentity, true,
                                 events, kTouchEventCapacity);
    CHECK(produced == 2 && events[0].action == TouchAction::End &&
              events[0].last == false && events[1].action == TouchAction::End &&
              events[1].last == true && t2.activeCount == 0,
          "suspend releases all active fingers with last=true only on the last");
}

// CASE 10: the stale release is NOT repeated when the pointer this frame
// released IS the guest's stale pointer.
void caseNoDoubleRelease() {
    TouchTracker tracker{};
    TouchGuestState guest{};
    guest.down = false;

    TouchSample down[1];
    down[0] = sample(640, 360, 5u, true, false);
    TouchEvent events[kTouchEventCapacity];
    rr3PlanTouchFrame(down, 1, &tracker, guest, kIdentity, false, events,
                      kTouchEventCapacity);

    // The guest still reports the pointer it was given, still down.
    guest.down = true;
    guest.pointerId = 5;
    guest.x = 640;
    guest.y = 360;

    // The finger lifts and a new one lands in the same frame.
    TouchSample lift[2];
    lift[0] = sample(640, 360, 5u, false, true);
    lift[1] = sample(700, 400, 6u, true, false);
    const int produced =
        rr3PlanTouchFrame(lift, 2, &tracker, guest, kIdentity, false, events,
                          kTouchEventCapacity);
    CHECK(produced == 2, "the lift and the next press are two events");
    CHECK(produced >= 1 && events[0].action == TouchAction::End,
          "the lift comes first");
    CHECK(produced >= 2 && events[1].action == TouchAction::Begin,
          "the next press comes second");
    CHECK(produced >= 2 && events[1].pointerId == 6,
          "the next press carries the new finger's id");
    CHECK(produced >= 1 && events[0].pointerId == 5,
          "the lift carries the old finger's id");
}

// CASE 11: the present rectangle.
//
// The guest's view is FIT into the output and centred, so the guest's pixels
// are never stretched: a 4:3 view on a 16:9 screen keeps its own ratio and
// the leftover space stays black.  The present blit and the touch mapping
// both use this rectangle, so its numbers are pinned here rather than left
// in a comment.
void casePresentRect() {
    const rr3::GfxPresentRect wide = rr3::gfxFitRect(1280, 720, 1280, 720);
    CHECK(wide.x == 0 && wide.y == 0,
          "a 16:9 view on a 16:9 output starts at the origin");
    CHECK(wide.width == 1280 && wide.height == 720,
          "a 16:9 view on a 16:9 output fills it");

    const rr3::GfxPresentRect tablet = rr3::gfxFitRect(1280, 720, 2048, 1536);
    CHECK(tablet.width == 960 && tablet.height == 720,
          "a 4:3 view on a 16:9 output is 960x720");
    CHECK(tablet.x == 160 && tablet.y == 0,
          "the 4:3 view is centred between two 160-pixel bars");

    const rr3::GfxPresentRect other = rr3::gfxFitRect(1280, 720, 1024, 768);
    CHECK(other.width == 960 && other.height == 720,
          "a 4:3 view of another size fits the same way");
    CHECK(other.x == 160, "the 4:3 view stays centred");

    const rr3::GfxPresentRect degenerate =
        rr3::gfxFitRect(0, 0, 2048, 1536);
    CHECK(degenerate.width == 0 && degenerate.height == 0,
          "a degenerate output does not divide by zero");
}

// CASE 12: a letterboxed view.
//
// The digitizer still reports the OUTPUT's pixels, but the guest's view is
// shown in a rectangle of that output.  A tap on a bar is a tap on nothing,
// and a tap inside the rectangle has to land on the button the player sees.
void caseLetterboxedTouch() {
    const rr3::GfxPresentRect rect = rr3::gfxFitRect(1280, 720, 2048, 1536);
    TouchMapping mapping{1280, 720, 2048, 1536};
    mapping.sourceX = rect.x;
    mapping.sourceY = rect.y;
    mapping.sourceRectWidth = rect.width;
    mapping.sourceRectHeight = rect.height;

    TouchGuestState guest{};
    guest.down = false;

    // The centre of the content rectangle: 640 of the 160..1120 strip.
    TouchTracker tracker{};
    TouchSample down[1];
    down[0] = sample(640, 360, 0u, true, false);
    TouchEvent events[kTouchEventCapacity];
    const int produced = rr3PlanTouchFrame(down, 1, &tracker, guest, mapping,
                                           false, events, kTouchEventCapacity);
    CHECK(produced == 1 && events[0].action == TouchAction::Begin,
          "a tap in the content rectangle presses");
    CHECK(produced == 1 && events[0].x == 1024,
          "the press lands on the guest's own x");
    CHECK(produced == 1 && events[0].y == 768,
          "the press lands on the guest's own y");

    // A tap on the left bar presses nothing at all.
    TouchTracker barTracker{};
    TouchSample bar[1];
    bar[0] = sample(80, 360, 0u, true, false);
    TouchEvent barEvents[kTouchEventCapacity];
    const int barProduced =
        rr3PlanTouchFrame(bar, 1, &barTracker, guest, mapping, false,
                          barEvents, kTouchEventCapacity);
    CHECK(barProduced == 0, "a tap on a letterbox bar presses nothing");
    CHECK(!barTracker.down, "a tap on a bar leaves no finger held");

    // A finger that slides onto a bar is released: the guest must not keep a
    // button held for a finger that is no longer on its screen.
    TouchTracker slideTracker{};
    TouchSample press[1];
    press[0] = sample(640, 360, 0u, true, false);
    TouchEvent pressEvents[kTouchEventCapacity];
    rr3PlanTouchFrame(press, 1, &slideTracker, guest, mapping, false,
                      pressEvents, kTouchEventCapacity);
    TouchSample slide[1];
    slide[0] = sample(80, 360, 0u, false, false);
    TouchEvent slideEvents[kTouchEventCapacity];
    const int slideProduced =
        rr3PlanTouchFrame(slide, 1, &slideTracker, guest, mapping, false,
                          slideEvents, kTouchEventCapacity);
    CHECK(slideProduced == 1 && slideEvents[0].action == TouchAction::End,
          "a finger that slides onto a bar is released");
    CHECK(!slideTracker.down, "the tracker lets go of that finger");

    // A point off the DIGITIZER keeps the historical answer: clamped into
    // the view, not dropped.  "Off the physical screen" is not the same
    // thing as "on a letterbox bar".
    TouchTracker offTracker{};
    TouchSample off[1];
    off[0] = sample(9999, 9999, 0u, true, false);
    TouchEvent offEvents[kTouchEventCapacity];
    const int offProduced =
        rr3PlanTouchFrame(off, 1, &offTracker, guest, mapping, false,
                          offEvents, kTouchEventCapacity);
    CHECK(offProduced == 1, "a point off the digitizer still presses");
    CHECK(offTracker.x == 2047 && offTracker.y == 1535,
          "a point off the digitizer is clamped into the view");
}

}  // namespace

int main() {
    // Unbuffered: if a case crashes the process, the checks that already
    // ran are still on stdout, so the failure says WHERE it died.
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    caseFirstPressReleasesTheStalePointer();
    casePressWithoutAStalePointer();
    caseMove();
    caseLift();
    caseMapping();
    caseVanishingFinger();
    caseTapInOneFrame();
    caseSuspended();
    casePhotoModeTwoFingerPan();
    caseNoDoubleRelease();
    casePresentRect();
    caseLetterboxedTouch();

    std::printf("%s: %d checks, %d failures\n", g_failures == 0 ? "PASS" : "FAIL",
                g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
