#pragma once
//
// The pure conversion from a digitizer frame to the guest's touch events.
//
// WHY A SEPARATE, HEADER-ONLY, LIBNX-FREE HEADER. The conversion is the part
// of the hardware touch path with the interesting behaviour -- the pointer id,
// the stale-pointer release, the coordinate mapping -- and it is the part that
// can be PROVED without a touchscreen. It is kept free of libnx types and of
// JNI so a host test can compile it unchanged and drive it with synthetic
// samples; see native-switch/tests/test_guest_touch_hw.py.
//
// THE GUEST SIDE IS AN ORACLE, NOT A GUESS. The guest's own Java
// (reverse/java/sources/com/firemint/realracing/GLView.java) turns an Android
// MotionEvent into the four JNI calls:
//
//   getActionMasked() == 0 or 5   -> onTouchBeginJNI(id, x, y)
//   getActionMasked() == 2        -> onTouchMoveJNI(id, x, y)
//   getActionMasked() == 1 or 6   -> onTouchEndJNI(id, x, y, last)
//   getActionMasked() == 3        -> onTouchCancelJNI()
//
// with last == (getActionMasked() == 1), i.e. last is true only for the last
// pointer's ACTION_UP. The id is motionEvent.getPointerId(actionIndex): a
// small per-gesture integer.
//
// THE POINTER ID AND MULTI-TOUCH. The guest's native JNI handlers
// (onTouchBeginJNI -> 0x12b45f4 -> 0x13b90fc, onTouchMoveJNI -> 0x13b9790,
// onTouchEndJNI -> 0x13b9360) push every pointer into a full multi-touch
// std::vector<TouchPoint> keyed by pointerId, and only call ClearAllTouches
// (0x13bcb5c) when onTouchEndJNI is called with last=true (ACTION_UP, i.e. the
// final finger lifting). Only the legacy cursor mirror at touchObj+0x14..0x20
// is single-pointer (and ships with down=1, x=y=-1, so the very first press
// from zero tracked fingers releases that stale pointer first).
//
// Therefore the port tracks up to kMaxTrackedFingers (10) simultaneous Switch
// capacitive fingers, passing each finger's own digitizer finger_id as its
// Android pointerId and setting last=true ONLY when the active finger count
// drops to zero -- matching GLView.java's ACTION_POINTER_UP / ACTION_UP rules
// so Photo Mode two-finger camera pan/pinch, Customisation Vinyls two-finger
// scale/rotate, and multi-button touch controls all work natively.

namespace rr3 {

// One finger as the digitizer reported it, in the digitizer's own pixels.
struct TouchSample {
    int rawX;
    int rawY;
    unsigned int finger;  // the digitizer's finger id (0..15)
    bool start;           // the finger landed on this frame
    bool end;             // the finger lifted on this frame
};

// The guest's own touch state, read back from the guest's touch object.
struct TouchGuestState {
    bool down;  // the guest believes a finger is down
    int pointerId;
    int x;
    int y;
};

// What the guest has to be told.
enum class TouchAction {
    Begin,    // onTouchBeginJNI(id, x, y)
    Move,     // onTouchMoveJNI(id, x, y)
    End,      // onTouchEndJNI(id, x, y, last=true)
    Release,  // onTouchEndJNI(id, x, y, last=false): let go of a stale pointer
};

struct TouchEvent {
    TouchAction action;
    int pointerId;
    int x;
    int y;
    bool last;  // onTouchEndJNI's "last" flag
};

// Switch capacitive touchscreen supports up to 10 simultaneous fingers.
constexpr int kMaxTrackedFingers = 10;

struct TouchSlot {
    bool active;
    int pointerId;
    int x;
    int y;
    unsigned int finger;
};

// The port's view of all fingers it is currently driving (up to 10).
// The legacy summary fields (down/pointerId/x/y/finger) always mirror the
// first active slot so single-finger callers and telemetry stay compatible.
struct TouchTracker {
    bool down;
    int pointerId;
    int x;
    int y;
    unsigned int finger;
    int activeCount;
    TouchSlot slots[kMaxTrackedFingers];
};

// The coordinate mapping.
//
// The digitizer's native size and the guest's view size are BOTH named here
// so the 1:1 assumption is a value a test can change rather than a constant
// buried in the arithmetic. On a Switch the digitizer and the screen are both
// 1280x720 and the guest's view is 1280x720 (the port reports it through
// onViewChangedJNI(env, self, 1280, 720, 0, 0)), so the mapping is the
// identity -- but it is the identity BY CONSTRUCTION here, not by luck.
struct TouchMapping {
    int sourceWidth;   // the digitizer's native width
    int sourceHeight;  // the digitizer's native height
    int viewWidth;     // the guest's view width
    int viewHeight;    // the guest's view height
    // The rectangle of the DIGITIZER that actually shows the guest's view.
    //
    // The present path fits the view into the output and leaves bars when the
    // two aspect ratios differ, so the digitizer's pixels are not all the
    // guest's screen.  A tap on a bar is a tap on nothing, and a tap that
    // lands inside the rectangle has to land on the button the player sees.
    //
    // A zero extent means "the whole digitizer", which is the identity and
    // the historical behaviour.
    int sourceX = 0;
    int sourceY = 0;
    int sourceRectWidth = 0;
    int sourceRectHeight = 0;
};

// The rectangle of the digitizer that shows the guest's view, with the
// "whole digitizer" default applied.
inline int rr3TouchRectX(const TouchMapping& mapping) {
    return mapping.sourceX;
}

inline int rr3TouchRectY(const TouchMapping& mapping) {
    return mapping.sourceY;
}

inline int rr3TouchRectWidth(const TouchMapping& mapping) {
    return mapping.sourceRectWidth > 0 ? mapping.sourceRectWidth
                                       : mapping.sourceWidth;
}

inline int rr3TouchRectHeight(const TouchMapping& mapping) {
    return mapping.sourceRectHeight > 0 ? mapping.sourceRectHeight
                                        : mapping.sourceHeight;
}

// The maximum number of events one frame can produce: up to 10 fingers lifting,
// moving, or pressing (including single-frame taps) plus 1 stale-pointer release.
constexpr int kTouchEventCapacity = 32;

// One digitizer pixel -> one view pixel, scaled and clamped.
//
// Integer arithmetic on purpose: the guest truncates the float coordinates to
// int with FCVTZS, so the guest has always seen integers and a rounding
// difference here would be a difference the guest cannot represent.
inline int rr3TouchMapAxis(int raw, int source, int view) {
    if (source <= 0 || view <= 0) {
        return 0;
    }
    long long scaled =
        (static_cast<long long>(raw) * static_cast<long long>(view)) /
        static_cast<long long>(source);
    if (scaled < 0) {
        scaled = 0;
    }
    if (scaled > static_cast<long long>(view) - 1) {
        scaled = static_cast<long long>(view) - 1;
    }
    return static_cast<int>(scaled);
}

// One digitizer pixel -> one view pixel, through the rectangle that shows it.
//
// The origin is subtracted first, so a digitizer point outside the rectangle
// maps to the edge of the view rather than to a wildly wrong place.
inline int rr3TouchMapAxisRect(int raw, int origin, int extent, int view) {
    if (extent <= 0 || view <= 0) {
        return 0;
    }
    long long scaled =
        (static_cast<long long>(raw - origin) * static_cast<long long>(view)) /
        static_cast<long long>(extent);
    if (scaled < 0) {
        scaled = 0;
    }
    if (scaled > static_cast<long long>(view) - 1) {
        scaled = static_cast<long long>(view) - 1;
    }
    return static_cast<int>(scaled);
}

// True when the digitizer point can reach the guest's view.
//
// Two different situations, two different answers:
//
//   * A point INSIDE the digitizer but OUTSIDE the rectangle that shows the
//     view is on a letterbox bar.  It is on the screen, but it is not on the
//     guest's screen, and it must not press anything.
//   * A point OUTSIDE the digitizer itself is the "finger dragged off the
//     physical screen" case.  That keeps the historical answer: it is
//     CLAMPED into the view, not dropped.
inline bool rr3TouchReachesView(const TouchMapping& mapping, int rawX,
                                int rawY) {
    const int width = rr3TouchRectWidth(mapping);
    const int height = rr3TouchRectHeight(mapping);
    if (width <= 0 || height <= 0) {
        return false;
    }
    if (rawX < 0 || rawY < 0 ||
        rawX >= mapping.sourceWidth || rawY >= mapping.sourceHeight) {
        return true;
    }
    return rawX >= rr3TouchRectX(mapping) &&
           rawX < rr3TouchRectX(mapping) + width &&
           rawY >= rr3TouchRectY(mapping) &&
           rawY < rr3TouchRectY(mapping) + height;
}

// Converts one frame of digitizer samples into the guest events it implies.
// Returns the number of events written to `out`, which is at most
// outCapacity (events past the capacity are DROPPED, the tracker is still
// advanced -- an overflow means the caller sized the buffer wrong).
//
// The rules, in order:
//
//   1. The finger the tracker is driving is released (End, last=true) when the
//      digitizer says it is gone -- either because the sample carries the End
//      attribute, or because the finger vanished between frames. A lift that
//      is never delivered leaves the guest holding a pressed button forever.
//   2. A new finger is pressed (Begin) only while no finger is being driven.
//   3. Before that press, the guest's OWN stale pointer is released FIRST
//      (End, last=false) when the guest still believes a finger is down. This
//      is the trap the guest's shipped down=1 sets: without the release the
//      engine's "store only when no finger is down" branch drops the press.
//   4. While `suspend` is true the plan emits the release of the finger this
//      port holds and nothing else. `suspend` is set when something else owns
//      the guest's touch path -- the file control's script, or the guest being
//      paused or unfocused -- so the hardware path never presses into a
//      gesture that is not its own.
//
// `guest` is the guest's own state, read back from the guest's touch object;
// it is an INPUT, not something this function guesses.
inline int rr3PlanTouchFrame(const TouchSample* samples, int sampleCount,
                             TouchTracker* tracker,
                             const TouchGuestState& guest,
                             const TouchMapping& mapping, bool suspend,
                             TouchEvent* out, int outCapacity) {
    if (tracker == nullptr || out == nullptr || outCapacity <= 0) {
        return 0;
    }
    int produced = 0;
    auto emit = [&](TouchAction action, int pointerId, int x, int y, bool last) {
        if (produced < outCapacity) {
            out[produced].action = action;
            out[produced].pointerId = pointerId;
            out[produced].x = x;
            out[produced].y = y;
            out[produced].last = last;
            ++produced;
        }
    };
    const auto mapX = [&](int raw) {
        return rr3TouchMapAxisRect(raw, rr3TouchRectX(mapping),
                                   rr3TouchRectWidth(mapping),
                                   mapping.viewWidth);
    };
    const auto mapY = [&](int raw) {
        return rr3TouchMapAxisRect(raw, rr3TouchRectY(mapping),
                                   rr3TouchRectHeight(mapping),
                                   mapping.viewHeight);
    };

    auto syncSummary = [&]() {
        tracker->down = false;
        tracker->activeCount = 0;
        for (int i = 0; i < kMaxTrackedFingers; ++i) {
            if (tracker->slots[i].active) {
                if (!tracker->down) {
                    tracker->down = true;
                    tracker->pointerId = tracker->slots[i].pointerId;
                    tracker->x = tracker->slots[i].x;
                    tracker->y = tracker->slots[i].y;
                    tracker->finger = tracker->slots[i].finger;
                }
                ++tracker->activeCount;
            }
        }
    };

    // Recompute activeCount cleanly from slots in case caller zero-initialized.
    syncSummary();
    const bool hadActiveAtStart = tracker->activeCount > 0;

    int releasedIds[kMaxTrackedFingers];
    int releasedCount = 0;
    auto recordReleased = [&](int pid) {
        if (releasedCount < kMaxTrackedFingers) {
            releasedIds[releasedCount++] = pid;
        }
    };
    auto wasReleasedThisFrame = [&](int pid) {
        for (int i = 0; i < releasedCount; ++i) {
            if (releasedIds[i] == pid) {
                return true;
            }
        }
        return false;
    };

    if (suspend) {
        // Something else owns the guest's touch path. Let go of every finger
        // we currently hold, setting last=true ONLY on the final lift.
        for (int i = 0; i < kMaxTrackedFingers; ++i) {
            if (!tracker->slots[i].active) {
                continue;
            }
            tracker->slots[i].active = false;
            --tracker->activeCount;
            const bool isLast = (tracker->activeCount == 0);
            emit(TouchAction::End, tracker->slots[i].pointerId,
                 tracker->slots[i].x, tracker->slots[i].y, isLast);
            recordReleased(tracker->slots[i].pointerId);
        }
        syncSummary();
        return produced;
    }

    // 1. Update already-tracked fingers: emit End for any finger that vanished,
    //    carries HidTouchAttribute_End, or slid onto a letterbox bar.
    for (int i = 0; i < kMaxTrackedFingers; ++i) {
        TouchSlot& slot = tracker->slots[i];
        if (!slot.active) {
            continue;
        }
        const TouchSample* found = nullptr;
        if (samples != nullptr) {
            for (int s = 0; s < sampleCount; ++s) {
                if (samples[s].finger == slot.finger) {
                    found = &samples[s];
                    break;
                }
            }
        }
        if (found == nullptr) {
            slot.active = false;
            --tracker->activeCount;
            const bool isLast = (tracker->activeCount == 0);
            emit(TouchAction::End, slot.pointerId, slot.x, slot.y, isLast);
            recordReleased(slot.pointerId);
        } else if (found->end) {
            const int vx = mapX(found->rawX);
            const int vy = mapY(found->rawY);
            slot.active = false;
            --tracker->activeCount;
            const bool isLast = (tracker->activeCount == 0);
            emit(TouchAction::End, slot.pointerId, vx, vy, isLast);
            recordReleased(slot.pointerId);
        } else if (!rr3TouchReachesView(mapping, found->rawX, found->rawY)) {
            slot.active = false;
            --tracker->activeCount;
            const bool isLast = (tracker->activeCount == 0);
            emit(TouchAction::End, slot.pointerId, slot.x, slot.y, isLast);
            recordReleased(slot.pointerId);
        } else {
            const int vx = mapX(found->rawX);
            const int vy = mapY(found->rawY);
            if (vx != slot.x || vy != slot.y) {
                emit(TouchAction::Move, slot.pointerId, vx, vy, false);
                slot.x = vx;
                slot.y = vy;
            }
        }
    }

    // 2. Press every newly landed finger (up to kMaxTrackedFingers active at once).
    bool releasedStale = false;
    if (samples != nullptr && sampleCount > 0) {
        for (int s = 0; s < sampleCount; ++s) {
            const TouchSample& cur = samples[s];
            // Skip if already tracked or already lifted this frame.
            bool alreadyTracked = false;
            for (int i = 0; i < kMaxTrackedFingers; ++i) {
                if (tracker->slots[i].active &&
                    tracker->slots[i].finger == cur.finger) {
                    alreadyTracked = true;
                    break;
                }
            }
            if (alreadyTracked || wasReleasedThisFrame(static_cast<int>(cur.finger))) {
                continue;
            }
            if (cur.end && !cur.start) {
                // Already-down finger lifting on this frame; do not re-press.
                continue;
            }
            if (!rr3TouchReachesView(mapping, cur.rawX, cur.rawY)) {
                continue;
            }
            int freeSlot = -1;
            for (int i = 0; i < kMaxTrackedFingers; ++i) {
                if (!tracker->slots[i].active) {
                    freeSlot = i;
                    break;
                }
            }
            if (freeSlot < 0) {
                break;
            }
            // Release the guest's shipped stale pointer (down=1, x=y=-1) ONLY
            // when transitioning from zero tracked fingers to the first press.
            if (!hadActiveAtStart && !releasedStale && guest.down &&
                !wasReleasedThisFrame(guest.pointerId)) {
                emit(TouchAction::Release, guest.pointerId, guest.x, guest.y,
                     false);
                releasedStale = true;
            }
            const int vx = mapX(cur.rawX);
            const int vy = mapY(cur.rawY);
            const int pid = static_cast<int>(cur.finger);
            emit(TouchAction::Begin, pid, vx, vy, false);
            if (cur.end) {
                // Single-frame tap (start && end): emit End immediately.
                const bool isLast = (tracker->activeCount == 0);
                emit(TouchAction::End, pid, vx, vy, isLast);
            } else {
                tracker->slots[freeSlot].active = true;
                tracker->slots[freeSlot].pointerId = pid;
                tracker->slots[freeSlot].x = vx;
                tracker->slots[freeSlot].y = vy;
                tracker->slots[freeSlot].finger = cur.finger;
                ++tracker->activeCount;
            }
        }
    }

    syncSummary();
    return produced;
}

}  // namespace rr3
